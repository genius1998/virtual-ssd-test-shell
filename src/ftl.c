/*
 * ftl.c - 페이지 매핑 FTL 구현
 *
 * 블록 배치 (UBI의 EC 헤더와 같은 방식)
 *   page 0      : 블록 헤더 (매직, 지우기 횟수, CRC) - 지운 직후에 기록
 *   page 1..N-1 : 데이터 페이지. 앞부분에 메타데이터 + 값, 나머지는 0xFF
 *
 * 데이터 페이지 메타데이터
 *   magic | lba | seq(전역 프로그램 순번) | host(누적 호스트 쓰기) |
 *   gc_runs | wl_runs | meta_crc | value[12] | data_crc
 *   -> 마운트 시 최대 seq/host 값으로 통계(WAF)를 복원한다.
 *
 * 전원 차단 안전성: 새 페이지를 먼저 쓰고(이전 페이지는 그대로 둠),
 * GC는 유효 페이지 복사가 끝난 뒤에만 희생 블록을 지운다.
 * 어느 시점에 끊겨도 마운트 시 seq가 가장 큰 사본이 살아남는다.
 */
#include "ftl.h"
#include "nand.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define MAGIC_HDR  0x424C5446U   /* "FTLB" */
#define MAGIC_DATA 0x444C5446U   /* "FTLD" */

#define GC_LOW_WATER   1          /* 빈 블록이 이 개수 이하로 떨어지면 GC */
#define L2P_UNMAPPED  -1
#define L2P_LOST      -2

enum bstate { B_FREE, B_DIRTY, B_ACTIVE, B_USED, B_RETIRING, B_BAD };

typedef struct {
    uint32_t magic, ec, first, count, crc;
} blk_hdr_t;

typedef struct {
    uint32_t magic, lba, seq, host, gc_runs, wl_runs;
    uint32_t meta_crc;        /* 위 메타데이터 보호 (마운트 시 L2P 재구성에 사용) */
    char value[12];
    uint32_t data_crc;        /* 값 보호 (읽을 때 검사) */
} page_meta_t;

static uint32_t crc32(const void *data, size_t len);

static int meta_ok(const page_meta_t *m)
{
    return m->magic == MAGIC_DATA &&
           m->meta_crc == crc32(m, offsetof(page_meta_t, meta_crc));
}

static int data_ok(const page_meta_t *m)
{
    return m->data_crc == crc32(m->value, sizeof(m->value));
}

typedef struct {
    uint8_t  state;
    uint8_t  ec_known;
    uint32_t ec;      /* 지우기 횟수 */
    uint32_t valid;   /* 유효 페이지 수 */
    uint32_t wp;      /* 다음에 쓸 페이지 */
} blk_t;

struct ftl {
    ftl_config_t cfg;
    nand_t *nand;
    nand_geo_t geo;
    uint32_t ppb;            /* pages per block */
    blk_t *blk;              /* 영역 내 블록 (index 0 = first_block) */
    int32_t *p2l;            /* 영역 내 물리 페이지 -> LBA (-1: 무효/빈 페이지) */
    int32_t l2p[FTL_LBA_COUNT];
    int active;              /* 현재 쓰는 블록 (-1: 없음) */
    int in_gc;
    uint32_t seq, host, gc_runs, wl_runs, gc_copies, factory_bad, grown_bad;
    uint8_t *buf;
};

/* ---------------- 유틸 ---------------- */
static uint32_t crc32(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint32_t c = 0xFFFFFFFFU;
    size_t i;
    int k;

    for (i = 0; i < len; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
    }
    return ~c;
}

static int all_ff(const void *data, size_t len)
{
    const uint8_t *p = data;
    size_t i;
    for (i = 0; i < len; i++)
        if (p[i] != 0xFF)
            return 0;
    return 1;
}

static uint32_t env_u32(const char *name, uint32_t def)
{
    const char *s = getenv(name);
    char *end;
    unsigned long v;
    if (!s || !*s)
        return def;
    v = strtoul(s, &end, 0);
    return *end ? def : (uint32_t)v;
}

void ftl_config_from_env(ftl_config_t *cfg)
{
    const char *dev = getenv("SSD_NAND");
    cfg->device = (dev && *dev) ? dev : "nand.img";
    cfg->first_block = env_u32("SSD_NAND_FIRST", 0);
    cfg->block_count = env_u32("SSD_NAND_BLOCKS", 8);
    cfg->wl_threshold = env_u32("SSD_WL_THRESHOLD", 10);
}

static uint32_t pblk(const ftl_t *f, int b) { return f->cfg.first_block + (uint32_t)b; }
static int32_t  pidx(const ftl_t *f, int b, uint32_t pg) { return (int32_t)(b * f->ppb + pg); }

static int free_blocks(const ftl_t *f)
{
    uint32_t i;
    int n = 0;
    for (i = 0; i < f->cfg.block_count; i++)
        if (f->blk[i].state == B_FREE || f->blk[i].state == B_DIRTY)
            n++;
    return n;
}

/* ---------------- 블록 관리 ---------------- */
static void retire_block(ftl_t *f, int b)
{
    nand_mark_bad(f->nand, pblk(f, b));
    f->blk[b].state = B_BAD;
    f->blk[b].valid = 0;
    f->grown_bad++;
    if (f->active == b)
        f->active = -1;
}

/* 블록을 지우고 헤더(지우기 횟수)를 기록한다. 실패하면 배드 처리 */
static int erase_block(ftl_t *f, int b)
{
    blk_hdr_t h;
    uint32_t i;
    int r = nand_erase_block(f->nand, pblk(f, b));

    if (r == NAND_EIO) {
        retire_block(f, b);
        return FTL_ERR_IO;
    }
    if (r != NAND_OK)
        return FTL_ERR_IO;

    f->blk[b].ec++;
    f->blk[b].ec_known = 1;
    for (i = 0; i < f->ppb; i++)
        f->p2l[pidx(f, b, i)] = -1;
    f->blk[b].valid = 0;

    memset(f->buf, 0xFF, f->geo.page_size);
    h.magic = MAGIC_HDR;
    h.ec = f->blk[b].ec;
    h.first = f->cfg.first_block;
    h.count = f->cfg.block_count;
    h.crc = crc32(&h, offsetof(blk_hdr_t, crc));
    memcpy(f->buf, &h, sizeof(h));
    r = nand_program_page(f->nand, pblk(f, b), 0, f->buf);
    if (r == NAND_EIO) {
        retire_block(f, b);
        return FTL_ERR_IO;
    }
    if (r != NAND_OK)
        return FTL_ERR_IO;
    f->blk[b].wp = 1;
    f->blk[b].state = B_FREE;
    return FTL_OK;
}

/* 동적 웨어 레벨링: 빈 블록 중 지우기 횟수가 가장 적은 블록 */
static int alloc_block(ftl_t *f)
{
    for (;;) {
        int best = -1;
        uint32_t i;
        for (i = 0; i < f->cfg.block_count; i++) {
            blk_t *k = &f->blk[i];
            if (k->state != B_FREE && k->state != B_DIRTY)
                continue;
            if (best < 0 || k->ec < f->blk[best].ec)
                best = (int)i;
        }
        if (best < 0)
            return -1;
        if (f->blk[best].state == B_DIRTY && erase_block(f, best) != FTL_OK) {
            if (f->blk[best].state == B_BAD)
                continue;           /* 지우기 실패 -> 다음 후보 */
            return -1;
        }
        return best;
    }
}

static int gc_if_needed(ftl_t *f);

static int ensure_active(ftl_t *f)
{
    int b;

    if (f->active >= 0 && f->blk[f->active].wp < f->ppb)
        return FTL_OK;
    if (f->active >= 0) {
        f->blk[f->active].state = B_USED;
        f->active = -1;
    }
    if (!f->in_gc) {
        int r = gc_if_needed(f);
        if (r != FTL_OK)
            return r;
        if (f->active >= 0 && f->blk[f->active].wp < f->ppb)
            return FTL_OK;       /* GC가 연 블록에 이어서 쓴다 */
        if (f->active >= 0) {
            f->blk[f->active].state = B_USED;
            f->active = -1;
        }
    }
    b = alloc_block(f);
    if (b < 0)
        return FTL_ERR_NOSPACE;
    f->blk[b].state = B_ACTIVE;
    f->active = b;
    return FTL_OK;
}

static void relocate_block(ftl_t *f, int b);

/* 데이터 한 페이지를 현재 블록에 기록하고 L2P를 갱신한다 */
static int program_data(ftl_t *f, uint32_t lba, const char *value)
{
    for (;;) {
        page_meta_t m;
        int b, r;
        uint32_t pg;
        int32_t old, idx;

        r = ensure_active(f);
        if (r != FTL_OK)
            return r;
        b = f->active;
        pg = f->blk[b].wp;

        memset(f->buf, 0xFF, f->geo.page_size);
        memset(&m, 0, sizeof(m));
        m.magic = MAGIC_DATA;
        m.lba = lba;
        m.seq = f->seq + 1;
        m.host = f->host;
        m.gc_runs = f->gc_runs;
        m.wl_runs = f->wl_runs;
        memcpy(m.value, value, FTL_VALUE_LEN);
        m.meta_crc = crc32(&m, offsetof(page_meta_t, meta_crc));
        m.data_crc = crc32(m.value, sizeof(m.value));
        memcpy(f->buf, &m, sizeof(m));

        r = nand_program_page(f->nand, pblk(f, b), pg, f->buf);
        f->blk[b].wp++;          /* 실패해도 이 페이지는 다시 쓰지 않는다 */

        if (r == NAND_OK) {
            f->seq++;
            idx = pidx(f, b, pg);
            old = f->l2p[lba];
            if (old >= 0) {
                f->p2l[old] = -1;
                f->blk[old / (int32_t)f->ppb].valid--;
            }
            f->l2p[lba] = idx;
            f->p2l[idx] = (int32_t)lba;
            f->blk[b].valid++;
            if (f->blk[b].wp >= f->ppb) {
                f->blk[b].state = B_USED;
                f->active = -1;
            }
            return FTL_OK;
        }
        if (r != NAND_EIO)
            return FTL_ERR_IO;

        /* 프로그램 실패(grown bad block): 유효 데이터를 옮기고 블록 폐기 후 재시도 */
        f->blk[b].state = B_RETIRING;
        f->active = -1;
        relocate_block(f, b);
        retire_block(f, b);
    }
}

/* 블록의 유효 페이지를 모두 다른 블록으로 복사 */
static int copy_valid_pages(ftl_t *f, int b)
{
    uint32_t pg;
    int saved = f->in_gc;
    int rc = FTL_OK;

    f->in_gc = 1;
    for (pg = 1; pg < f->blk[b].wp; pg++) {
        page_meta_t m;
        int32_t idx = pidx(f, b, pg);
        int32_t lba = f->p2l[idx];

        if (lba < 0)
            continue;
        if (nand_read_page(f->nand, pblk(f, b), pg, &m, sizeof(m)) != NAND_OK ||
            !meta_ok(&m) || m.lba != (uint32_t)lba || !data_ok(&m)) {
            /* 읽을 수 없는 데이터: 이후 read는 실패로 보고한다 */
            f->p2l[idx] = -1;
            f->blk[b].valid--;
            f->l2p[lba] = L2P_LOST;
            continue;
        }
        rc = program_data(f, (uint32_t)lba, m.value);
        if (rc != FTL_OK)
            break;
        f->gc_copies++;
    }
    f->in_gc = saved;
    return rc;
}

static void relocate_block(ftl_t *f, int b)
{
    copy_valid_pages(f, b);
}

/* GC 희생 블록 선택 */
static int pick_victim(ftl_t *f, int allow_wl)
{
    uint32_t i, max_ec = 0;
    int greedy = -1, cold = -1;

    for (i = 0; i < f->cfg.block_count; i++) {
        blk_t *k = &f->blk[i];
        if (k->state == B_BAD || k->state == B_RETIRING)
            continue;
        if (k->ec > max_ec)
            max_ec = k->ec;
        if (k->state != B_USED)
            continue;
        if (greedy < 0 || k->valid < f->blk[greedy].valid ||
            (k->valid == f->blk[greedy].valid && k->ec < f->blk[greedy].ec))
            greedy = (int)i;
        if (cold < 0 || k->ec < f->blk[cold].ec)
            cold = (int)i;
    }
    /* 정적 웨어 레벨링: 오래 안 바뀐(차가운) 데이터가 지우기 적은 블록을 붙잡고 있으면 옮긴다 */
    if (allow_wl && cold >= 0 && max_ec - f->blk[cold].ec > f->cfg.wl_threshold &&
        cold != greedy) {
        f->wl_runs++;
        return cold;
    }
    if (greedy >= 0 && f->blk[greedy].valid < f->ppb - 1)
        return greedy;
    return -1;
}

static int gc_once(ftl_t *f, int victim)
{
    int r = copy_valid_pages(f, victim);
    if (r != FTL_OK)
        return r;
    f->gc_runs++;
    f->blk[victim].state = B_DIRTY;
    r = erase_block(f, victim);
    if (r != FTL_OK && f->blk[victim].state != B_BAD)
        return r;
    return FTL_OK;
}

static int gc_if_needed(ftl_t *f)
{
    int first = 1, guard = (int)f->cfg.block_count * 4;
    int r = FTL_OK;

    if (free_blocks(f) > GC_LOW_WATER)
        return FTL_OK;
    f->in_gc = 1;
    while (free_blocks(f) <= GC_LOW_WATER) {
        int v = pick_victim(f, first);
        first = 0;
        if (v < 0 || guard-- <= 0) {
            /* 더 회수할 게 없다. 남은 빈 블록이 있으면 그걸로 진행 */
            r = free_blocks(f) > 0 ? FTL_OK : FTL_ERR_NOSPACE;
            break;
        }
        r = gc_once(f, v);
        if (r != FTL_OK)
            break;
    }
    f->in_gc = 0;
    return r;
}

/* ---------------- 마운트 ---------------- */
static int scan_block(ftl_t *f, int b, uint32_t *lba_seq, uint32_t *max_seq, int *max_blk)
{
    blk_hdr_t h;
    uint32_t pg;
    int bad = nand_is_bad(f->nand, pblk(f, b));
    blk_t *k = &f->blk[b];

    if (bad < 0)
        return FTL_ERR_IO;
    if (bad) {
        k->state = B_BAD;
        f->factory_bad++;
        return FTL_OK;
    }
    if (nand_read_page(f->nand, pblk(f, b), 0, &h, sizeof(h)) != NAND_OK)
        return FTL_ERR_IO;
    if (h.magic != MAGIC_HDR || h.crc != crc32(&h, offsetof(blk_hdr_t, crc))) {
        /* 헤더 없음: 처음 쓰는 블록이거나 다른 용도로 쓰던 블록 -> 지운 뒤 사용 */
        k->state = B_DIRTY;
        k->ec_known = 0;
        return FTL_OK;
    }
    k->ec = h.ec;
    k->ec_known = 1;
    k->wp = f->ppb;
    for (pg = 1; pg < f->ppb; pg++) {
        page_meta_t m;
        if (nand_read_page(f->nand, pblk(f, b), pg, &m, sizeof(m)) != NAND_OK)
            return FTL_ERR_IO;
        if (all_ff(&m, sizeof(m))) {
            k->wp = pg;
            break;
        }
        if (!meta_ok(&m) || m.lba >= FTL_LBA_COUNT)
            continue;            /* 깨진 페이지(쓰다 끊김 등): 무효 */
        if (m.seq > *max_seq) {
            *max_seq = m.seq;
            *max_blk = b;
        }
        if (m.host > f->host) f->host = m.host;
        if (m.gc_runs > f->gc_runs) f->gc_runs = m.gc_runs;
        if (m.wl_runs > f->wl_runs) f->wl_runs = m.wl_runs;
        if (f->l2p[m.lba] == L2P_UNMAPPED || m.seq > lba_seq[m.lba]) {
            f->l2p[m.lba] = pidx(f, b, pg);
            lba_seq[m.lba] = m.seq;
        }
    }
    k->state = (k->wp == 1) ? B_FREE : B_USED;
    return FTL_OK;
}

int ftl_mount(ftl_t **out, const ftl_config_t *cfg)
{
    ftl_t *f;
    uint32_t i, lba_seq[FTL_LBA_COUNT], max_seq = 0, known = 0;
    uint64_t ec_sum = 0;
    int max_blk = -1, r;

    *out = NULL;
    f = calloc(1, sizeof(*f));
    if (!f)
        return FTL_ERR_IO;
    f->cfg = *cfg;
    f->active = -1;
    f->nand = nand_open(cfg->device, &f->geo);
    if (!f->nand) {
        free(f);
        return FTL_ERR_IO;
    }
    f->ppb = f->geo.pages_per_block;
    if (cfg->block_count < 4 || cfg->first_block + cfg->block_count > f->geo.block_count ||
        f->ppb < 2 || f->geo.page_size < sizeof(page_meta_t) ||
        (uint64_t)(cfg->block_count - 2) * (f->ppb - 1) < FTL_LBA_COUNT) {
        fprintf(stderr, "ftl: bad region %u+%u (device has %u blocks)\n",
                cfg->first_block, cfg->block_count, f->geo.block_count);
        ftl_unmount(f);
        return FTL_ERR_CONFIG;
    }
    f->blk = calloc(cfg->block_count, sizeof(blk_t));
    f->p2l = malloc(sizeof(int32_t) * cfg->block_count * f->ppb);
    f->buf = malloc(f->geo.page_size);
    if (!f->blk || !f->p2l || !f->buf) {
        ftl_unmount(f);
        return FTL_ERR_IO;
    }
    for (i = 0; i < cfg->block_count * f->ppb; i++)
        f->p2l[i] = -1;
    for (i = 0; i < FTL_LBA_COUNT; i++) {
        f->l2p[i] = L2P_UNMAPPED;
        lba_seq[i] = 0;
    }

    for (i = 0; i < cfg->block_count; i++) {
        r = scan_block(f, (int)i, lba_seq, &max_seq, &max_blk);
        if (r != FTL_OK) {
            ftl_unmount(f);
            return r;
        }
    }
    f->seq = max_seq;

    /* 유효 페이지 수와 역매핑 재구성 */
    for (i = 0; i < FTL_LBA_COUNT; i++) {
        int32_t idx = f->l2p[i];
        if (idx >= 0) {
            f->p2l[idx] = (int32_t)i;
            f->blk[idx / (int32_t)f->ppb].valid++;
        }
    }
    /* 헤더가 없던 블록의 지우기 횟수는 평균값으로 추정 */
    for (i = 0; i < cfg->block_count; i++)
        if (f->blk[i].ec_known) {
            ec_sum += f->blk[i].ec;
            known++;
        }
    for (i = 0; i < cfg->block_count; i++)
        if (!f->blk[i].ec_known && f->blk[i].state != B_BAD)
            f->blk[i].ec = known ? (uint32_t)(ec_sum / known) : 0;

    /* 마지막으로 쓰던 블록에 빈 페이지가 남아 있으면 이어서 쓴다 */
    if (max_blk >= 0 && f->blk[max_blk].state == B_USED && f->blk[max_blk].wp < f->ppb) {
        f->blk[max_blk].state = B_ACTIVE;
        f->active = max_blk;
    }
    *out = f;
    return FTL_OK;
}

void ftl_unmount(ftl_t *f)
{
    if (!f)
        return;
    nand_close(f->nand);
    free(f->blk);
    free(f->p2l);
    free(f->buf);
    free(f);
}

/* ---------------- 외부 API ---------------- */
int ftl_write(ftl_t *f, uint32_t lba, const char *value)
{
    if (lba >= FTL_LBA_COUNT)
        return FTL_ERR_CONFIG;
    f->host++;
    return program_data(f, lba, value);
}

int ftl_read(ftl_t *f, uint32_t lba, char *out)
{
    page_meta_t m;
    int32_t idx;
    int b;
    uint32_t pg;

    if (lba >= FTL_LBA_COUNT)
        return FTL_ERR_CONFIG;
    idx = f->l2p[lba];
    if (idx == L2P_UNMAPPED) {
        strcpy(out, "0x00000000");
        return FTL_OK;
    }
    if (idx == L2P_LOST)
        return FTL_ERR_CORRUPT;
    b = idx / (int32_t)f->ppb;
    pg = (uint32_t)(idx % (int32_t)f->ppb);
    if (nand_read_page(f->nand, pblk(f, b), pg, &m, sizeof(m)) != NAND_OK)
        return FTL_ERR_IO;
    if (!meta_ok(&m) || m.lba != lba || !data_ok(&m))
        return FTL_ERR_CORRUPT;
    memcpy(out, m.value, FTL_VALUE_LEN);
    out[FTL_VALUE_LEN] = '\0';
    return FTL_OK;
}

int ftl_format(ftl_t *f)
{
    uint32_t i;
    for (i = 0; i < f->cfg.block_count; i++) {
        if (f->blk[i].state == B_BAD)
            continue;
        if (erase_block(f, (int)i) != FTL_OK && f->blk[i].state != B_BAD)
            return FTL_ERR_IO;
    }
    for (i = 0; i < FTL_LBA_COUNT; i++)
        f->l2p[i] = L2P_UNMAPPED;
    f->active = -1;
    f->seq = f->host = f->gc_runs = f->wl_runs = 0;
    return FTL_OK;
}

static const char *state_name(int s)
{
    static const char *names[] = { "free", "dirty", "active", "used", "retiring", "bad" };
    return names[s];
}

void ftl_print_stats(ftl_t *f, FILE *out)
{
    uint32_t i, good = 0, bad = 0, mapped = 0;
    uint32_t ec_min = 0xFFFFFFFFU, ec_max = 0;
    uint64_t ec_sum = 0;
    uint32_t gc_writes = f->seq >= f->host ? f->seq - f->host : 0;

    for (i = 0; i < FTL_LBA_COUNT; i++)
        if (f->l2p[i] >= 0)
            mapped++;
    for (i = 0; i < f->cfg.block_count; i++) {
        if (f->blk[i].state == B_BAD) {
            bad++;
            continue;
        }
        good++;
        ec_sum += f->blk[i].ec;
        if (f->blk[i].ec < ec_min) ec_min = f->blk[i].ec;
        if (f->blk[i].ec > ec_max) ec_max = f->blk[i].ec;
    }
    if (!good)
        ec_min = 0;

    fprintf(out, "backend      : %s (%s)\n", nand_backend_name(f->nand), f->cfg.device);
    fprintf(out, "geometry     : page %uB, %u pages/block, %u blocks on device\n",
            f->geo.page_size, f->ppb, f->geo.block_count);
    fprintf(out, "ftl region   : block %u..%u (%u blocks, %u good, %u bad)\n",
            f->cfg.first_block, f->cfg.first_block + f->cfg.block_count - 1,
            f->cfg.block_count, good, bad);
    fprintf(out, "mapped lba   : %u / %u\n", mapped, FTL_LBA_COUNT);
    fprintf(out, "host_writes  : %u\n", f->host);
    fprintf(out, "nand_writes  : %u (gc/relocate copies %u)\n", f->seq, gc_writes);
    fprintf(out, "waf          : %.3f\n", f->host ? (double)f->seq / f->host : 0.0);
    fprintf(out, "gc_runs      : %u (static wear-leveling %u)\n", f->gc_runs, f->wl_runs);
    fprintf(out, "erase_count  : total %llu, min %u, max %u, avg %.2f\n",
            (unsigned long long)ec_sum, ec_min, ec_max, good ? (double)ec_sum / good : 0.0);
    fprintf(out, "bad_blocks   : %u", bad);
    for (i = 0; i < f->cfg.block_count; i++)
        if (f->blk[i].state == B_BAD)
            fprintf(out, " %u", pblk(f, (int)i));
    fprintf(out, "\n");
    fprintf(out, "block  state     ec  valid  used\n");
    for (i = 0; i < f->cfg.block_count; i++) {
        blk_t *k = &f->blk[i];
        fprintf(out, "%5u  %-8s %3u  %5u  %4u\n", pblk(f, (int)i), state_name(k->state),
                k->ec, k->valid, k->state == B_BAD ? 0 : k->wp);
    }
}
