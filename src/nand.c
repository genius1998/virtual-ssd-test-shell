/*
 * nand.c - NAND 접근 계층 구현 (MTD 백엔드 + SIM 백엔드)
 */
#define _DEFAULT_SOURCE
#define _FILE_OFFSET_BITS 64
#include "nand.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __linux__
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <mtd/mtd-user.h>
#endif

enum { BACKEND_MTD, BACKEND_SIM };

struct nand {
    int backend;
    nand_geo_t geo;
#ifdef __linux__
    int fd;                 /* MTD */
#endif
    FILE *fp;               /* SIM */
    uint8_t *scratch;       /* 페이지 크기 버퍼 */
};

static int in_range(const nand_t *n, uint32_t blk, uint32_t pg)
{
    return blk < n->geo.block_count && pg < n->geo.pages_per_block;
}

/* ------------------------------------------------------------------ */
/* MTD 백엔드                                                           */
/* ------------------------------------------------------------------ */
#ifdef __linux__
static int mtd_open(nand_t *n, const char *path)
{
    struct mtd_info_user info;

    n->fd = open(path, O_RDWR);
    if (n->fd < 0) {
        fprintf(stderr, "nand: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (ioctl(n->fd, MEMGETINFO, &info) < 0) {
        fprintf(stderr, "nand: MEMGETINFO: %s\n", strerror(errno));
        close(n->fd);
        return -1;
    }
    if (info.type != MTD_NANDFLASH && info.type != MTD_MLCNANDFLASH)
        fprintf(stderr, "nand: warning: %s is not NAND (type %u)\n",
                path, info.type);
    if (info.writesize == 0 || info.erasesize % info.writesize != 0) {
        fprintf(stderr, "nand: unsupported geometry\n");
        close(n->fd);
        return -1;
    }
    n->geo.page_size = info.writesize;
    n->geo.pages_per_block = info.erasesize / info.writesize;
    n->geo.block_count = (uint32_t)(info.size / info.erasesize);
    n->geo.oob_size = info.oobsize;
    return 0;
}

static off_t mtd_off(const nand_t *n, uint32_t blk, uint32_t pg)
{
    return ((off_t)blk * n->geo.pages_per_block + pg) * n->geo.page_size;
}

static int mtd_read(nand_t *n, uint32_t blk, uint32_t pg, void *buf, size_t len)
{
    /* mtdchar는 ECC 정정 비트플립(-EUCLEAN)을 성공으로 돌려준다.
     * 정정 불가(-EBADMSG)도 데이터는 넘겨주므로 무결성은 FTL의 CRC로 확인한다. */
    ssize_t r = pread(n->fd, buf, len, mtd_off(n, blk, pg));
    if (r == (ssize_t)len)
        return NAND_OK;
    if (r < 0 && errno == EBADMSG)
        return NAND_OK;
    return NAND_ERR;
}

static int mtd_program(nand_t *n, uint32_t blk, uint32_t pg, const void *buf)
{
    ssize_t r = pwrite(n->fd, buf, n->geo.page_size, mtd_off(n, blk, pg));
    if (r == (ssize_t)n->geo.page_size)
        return NAND_OK;
    return (r < 0 && errno == EIO) ? NAND_EIO : NAND_ERR;
}

static int mtd_erase(nand_t *n, uint32_t blk)
{
    struct erase_info_user ei;

    ei.start = blk * (uint32_t)(n->geo.pages_per_block * n->geo.page_size);
    ei.length = n->geo.pages_per_block * n->geo.page_size;
    if (ioctl(n->fd, MEMERASE, &ei) == 0)
        return NAND_OK;
    return (errno == EIO) ? NAND_EIO : NAND_ERR;
}

static int mtd_is_bad(nand_t *n, uint32_t blk)
{
    loff_t ofs = (loff_t)blk * n->geo.pages_per_block * n->geo.page_size;
    int r = ioctl(n->fd, MEMGETBADBLOCK, &ofs);
    if (r < 0)
        return NAND_ERR;
    return r ? 1 : 0;
}

static int mtd_mark_bad(nand_t *n, uint32_t blk)
{
    loff_t ofs = (loff_t)blk * n->geo.pages_per_block * n->geo.page_size;
    return ioctl(n->fd, MEMSETBADBLOCK, &ofs) == 0 ? NAND_OK : NAND_ERR;
}
#endif /* __linux__ */

/* ------------------------------------------------------------------ */
/* SIM 백엔드: 이미지 파일                                               */
/*                                                                    */
/*   [헤더 64B][블록 메타 16B x 블록 수][데이터 page_size x 전체 페이지] */
/*                                                                    */
/* NAND 규칙: 지우면 0xFF, 지우지 않은 페이지 재프로그램 금지.           */
/* 고장 주입(환경 변수, 실제 nandsim 모듈 파라미터와 같은 의미):          */
/*   SSD_SIM_BADBLOCKS="3,7"  : 이미지 생성 시 공장 배드 블록           */
/*   SSD_SIM_WEAKBLOCKS="2:5" : 블록 2는 지우기 5회 뒤부터 지우기 실패   */
/*   SSD_SIM_PROGFAIL="4:10"  : 블록 4 의 페이지 10 프로그램 실패        */
/* ------------------------------------------------------------------ */
#define SIM_MAGIC 0x4D49534EU   /* "NSIM" */
#define SIM_HDR   64
#define SIM_BMETA 16

struct sim_hdr {
    uint32_t magic, page_size, pages_per_block, block_count;
};
struct sim_bmeta {
    uint32_t bad;
    uint32_t erase_count;   /* 시뮬레이터 내부 카운터 (weak block 판정용) */
    uint32_t reserved[2];
};

static long sim_bmeta_off(uint32_t blk) { return SIM_HDR + (long)blk * SIM_BMETA; }

static long long sim_page_off(const nand_t *n, uint32_t blk, uint32_t pg)
{
    return SIM_HDR + (long long)n->geo.block_count * SIM_BMETA +
           ((long long)blk * n->geo.pages_per_block + pg) * n->geo.page_size;
}

static int sim_seek(FILE *fp, long long off)
{
#ifdef _WIN32
    return _fseeki64(fp, off, SEEK_SET);
#else
    return fseeko(fp, (off_t)off, SEEK_SET);
#endif
}

static int sim_get_bmeta(nand_t *n, uint32_t blk, struct sim_bmeta *m)
{
    if (sim_seek(n->fp, sim_bmeta_off(blk)) != 0 ||
        fread(m, sizeof(*m), 1, n->fp) != 1)
        return NAND_ERR;
    return NAND_OK;
}

static int sim_put_bmeta(nand_t *n, uint32_t blk, const struct sim_bmeta *m)
{
    if (sim_seek(n->fp, sim_bmeta_off(blk)) != 0 ||
        fwrite(m, sizeof(*m), 1, n->fp) != 1 || fflush(n->fp) != 0)
        return NAND_ERR;
    return NAND_OK;
}

/* "a:b,c:d" 목록에서 blk 항목의 값을 찾는다. 없으면 -1 */
static long env_pair(const char *name, uint32_t blk, int want_second)
{
    const char *s = getenv(name);
    while (s && *s) {
        char *end;
        unsigned long a = strtoul(s, &end, 10), b = 0;
        if (end == s)
            break;
        if (*end == ':') {
            s = end + 1;
            b = strtoul(s, &end, 10);
        }
        if (a == blk)
            return want_second ? (long)b : 1;
        s = (*end == ',') ? end + 1 : end;
        if (*end != ',' )
            break;
    }
    return -1;
}

static int sim_create(nand_t *n, const char *path)
{
    struct sim_hdr h;
    struct sim_bmeta m;
    uint32_t b;
    long long total, i;
    n->fp = fopen(path, "w+b");
    if (!n->fp)
        return -1;
    h.magic = SIM_MAGIC;
    h.page_size = n->geo.page_size;
    h.pages_per_block = n->geo.pages_per_block;
    h.block_count = n->geo.block_count;
    {
        uint8_t pad[SIM_HDR];
        memset(pad, 0, sizeof(pad));
        memcpy(pad, &h, sizeof(h));
        fwrite(pad, sizeof(pad), 1, n->fp);
    }
    memset(&m, 0, sizeof(m));
    for (b = 0; b < n->geo.block_count; b++) {
        m.bad = env_pair("SSD_SIM_BADBLOCKS", b, 0) > 0;
        fwrite(&m, sizeof(m), 1, n->fp);
    }
    /* 공장 출하 상태: 모두 지워진(0xFF) 상태 */
    memset(n->scratch, 0xFF, n->geo.page_size);
    total = (long long)n->geo.block_count * n->geo.pages_per_block;
    for (i = 0; i < total; i++)
        fwrite(n->scratch, n->geo.page_size, 1, n->fp);
    return fflush(n->fp) == 0 ? 0 : -1;
}

static int sim_open(nand_t *n, const char *path)
{
    struct sim_hdr h;

    n->fp = fopen(path, "r+b");
    if (!n->fp) {
        /* 없으면 nandsim과 같은 기본 배치로 작게 생성: 2KiB x 64 페이지 */
        const char *nb = getenv("SSD_SIM_TOTAL_BLOCKS");
        n->geo.page_size = 2048;
        n->geo.pages_per_block = 64;
        n->geo.block_count = nb ? (uint32_t)strtoul(nb, NULL, 10) : 64;
        n->geo.oob_size = 64;
        if (n->geo.block_count == 0)
            return -1;
        n->scratch = malloc(n->geo.page_size);
        if (!n->scratch)
            return -1;
        return sim_create(n, path);
    }
    if (fread(&h, sizeof(h), 1, n->fp) != 1 || h.magic != SIM_MAGIC ||
        h.page_size == 0 || h.pages_per_block == 0 || h.block_count == 0) {
        fprintf(stderr, "nand: %s is not a SIM image\n", path);
        return -1;
    }
    n->geo.page_size = h.page_size;
    n->geo.pages_per_block = h.pages_per_block;
    n->geo.block_count = h.block_count;
    n->geo.oob_size = 64;
    return 0;
}

static int sim_read(nand_t *n, uint32_t blk, uint32_t pg, void *buf, size_t len)
{
    if (sim_seek(n->fp, sim_page_off(n, blk, pg)) != 0 ||
        fread(buf, len, 1, n->fp) != 1)
        return NAND_ERR;
    return NAND_OK;
}

static int sim_program(nand_t *n, uint32_t blk, uint32_t pg, const void *buf)
{
    struct sim_bmeta m;
    uint32_t i;
    long fail_pg;

    if (sim_get_bmeta(n, blk, &m) != NAND_OK)
        return NAND_ERR;
    if (m.bad)
        return NAND_EIO;
    /* NAND 규칙: 지워진 페이지에만 프로그램 가능 */
    if (sim_read(n, blk, pg, n->scratch, n->geo.page_size) != NAND_OK)
        return NAND_ERR;
    for (i = 0; i < n->geo.page_size; i++) {
        if (n->scratch[i] != 0xFF) {
            fprintf(stderr, "nand(sim): program to non-erased page %u:%u\n",
                    blk, pg);
            return NAND_ERR;
        }
    }
    fail_pg = env_pair("SSD_SIM_PROGFAIL", blk, 1);
    if (fail_pg >= 0 && (uint32_t)fail_pg == pg) {
        /* 실패한 프로그램은 일부 비트가 써진 쓰레기를 남긴다 */
        memset(n->scratch, 0xA5, 16);
        sim_seek(n->fp, sim_page_off(n, blk, pg));
        fwrite(n->scratch, 16, 1, n->fp);
        fflush(n->fp);
        return NAND_EIO;
    }
    if (sim_seek(n->fp, sim_page_off(n, blk, pg)) != 0 ||
        fwrite(buf, n->geo.page_size, 1, n->fp) != 1 || fflush(n->fp) != 0)
        return NAND_ERR;
    return NAND_OK;
}

static int sim_erase(nand_t *n, uint32_t blk)
{
    struct sim_bmeta m;
    uint32_t pg;
    long limit;

    if (sim_get_bmeta(n, blk, &m) != NAND_OK)
        return NAND_ERR;
    if (m.bad)
        return NAND_EIO;
    limit = env_pair("SSD_SIM_WEAKBLOCKS", blk, 1);
    if (limit >= 0 && m.erase_count >= (uint32_t)limit)
        return NAND_EIO;
    m.erase_count++;
    if (sim_put_bmeta(n, blk, &m) != NAND_OK)
        return NAND_ERR;
    memset(n->scratch, 0xFF, n->geo.page_size);
    if (sim_seek(n->fp, sim_page_off(n, blk, 0)) != 0)
        return NAND_ERR;
    for (pg = 0; pg < n->geo.pages_per_block; pg++)
        if (fwrite(n->scratch, n->geo.page_size, 1, n->fp) != 1)
            return NAND_ERR;
    return fflush(n->fp) == 0 ? NAND_OK : NAND_ERR;
}

static int sim_is_bad(nand_t *n, uint32_t blk)
{
    struct sim_bmeta m;
    if (sim_get_bmeta(n, blk, &m) != NAND_OK)
        return NAND_ERR;
    return m.bad ? 1 : 0;
}

static int sim_mark_bad(nand_t *n, uint32_t blk)
{
    struct sim_bmeta m;
    if (sim_get_bmeta(n, blk, &m) != NAND_OK)
        return NAND_ERR;
    m.bad = 1;
    return sim_put_bmeta(n, blk, &m);
}

/* ------------------------------------------------------------------ */
/* 공통 진입점                                                          */
/* ------------------------------------------------------------------ */
nand_t *nand_open(const char *spec, nand_geo_t *geo)
{
    nand_t *n = calloc(1, sizeof(*n));
    int r;

    if (!n)
        return NULL;
#ifdef __linux__
    n->fd = -1;
#endif
    if (strncmp(spec, "/dev/mtd", 8) == 0) {
#ifdef __linux__
        n->backend = BACKEND_MTD;
        r = mtd_open(n, spec);
#else
        fprintf(stderr, "nand: MTD backend needs Linux\n");
        r = -1;
#endif
    } else {
        n->backend = BACKEND_SIM;
        r = sim_open(n, spec);
    }
    if (r == 0 && !n->scratch)
        n->scratch = malloc(n->geo.page_size);
    if (r != 0 || !n->scratch) {
        nand_close(n);
        return NULL;
    }
    if (geo)
        *geo = n->geo;
    return n;
}

void nand_close(nand_t *n)
{
    if (!n)
        return;
#ifdef __linux__
    if (n->backend == BACKEND_MTD && n->fd >= 0)
        close(n->fd);
#endif
    if (n->fp)
        fclose(n->fp);
    free(n->scratch);
    free(n);
}

const char *nand_backend_name(const nand_t *n)
{
    return n->backend == BACKEND_MTD ? "mtd" : "sim";
}

#ifdef __linux__
#define DISPATCH(mtdcall, simcall) \
    return n->backend == BACKEND_MTD ? (mtdcall) : (simcall)
#else
#define DISPATCH(mtdcall, simcall) return (simcall)
#endif

int nand_read_page(nand_t *n, uint32_t blk, uint32_t pg, void *buf, size_t len)
{
    if (!in_range(n, blk, pg) || len > n->geo.page_size)
        return NAND_ERR;
    DISPATCH(mtd_read(n, blk, pg, buf, len), sim_read(n, blk, pg, buf, len));
}

int nand_program_page(nand_t *n, uint32_t blk, uint32_t pg, const void *buf)
{
    if (!in_range(n, blk, pg))
        return NAND_ERR;
    DISPATCH(mtd_program(n, blk, pg, buf), sim_program(n, blk, pg, buf));
}

int nand_erase_block(nand_t *n, uint32_t blk)
{
    if (!in_range(n, blk, 0))
        return NAND_ERR;
    DISPATCH(mtd_erase(n, blk), sim_erase(n, blk));
}

int nand_is_bad(nand_t *n, uint32_t blk)
{
    if (!in_range(n, blk, 0))
        return NAND_ERR;
    DISPATCH(mtd_is_bad(n, blk), sim_is_bad(n, blk));
}

int nand_mark_bad(nand_t *n, uint32_t blk)
{
    if (!in_range(n, blk, 0))
        return NAND_ERR;
    DISPATCH(mtd_mark_bad(n, blk), sim_mark_bad(n, blk));
}
