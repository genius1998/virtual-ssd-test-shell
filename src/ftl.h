/*
 * ftl.h - 페이지 매핑 FTL (Flash Translation Layer)
 *
 * 논리 주소(LBA 0~99) 하나를 NAND 페이지 하나에 매핑한다.
 *   - L2P 테이블    : LBA -> 물리 페이지
 *   - 무효 페이지 추적: 덮어쓰면 새 페이지에 쓰고 이전 페이지는 무효 처리
 *   - GC            : 빈 블록이 부족하면 유효 페이지가 가장 적은 블록을 골라 복사 후 지움
 *   - 웨어 레벨링    : 빈 블록은 지우기 횟수가 가장 적은 것부터 사용(동적),
 *                     지우기 횟수 차이가 임계값을 넘으면 차가운 블록을 옮김(정적)
 *   - 배드 블록      : 공장 배드 블록 건너뛰기, 프로그램/지우기 실패 블록은
 *                     유효 데이터를 옮긴 뒤 배드로 표시(재매핑)
 *
 * 매 실행마다 새 프로세스가 뜨므로 매핑 정보는 NAND 안에만 둔다.
 * 마운트할 때 각 페이지 앞부분의 메타데이터(LBA, 쓰기 순번, CRC)를 읽어
 * L2P 테이블을 다시 만든다. 같은 LBA가 여러 페이지에 있으면 순번이 큰 것이 최신이다.
 */
#ifndef FTL_H
#define FTL_H

#include <stdint.h>
#include <stdio.h>

#define FTL_LBA_COUNT 100
#define FTL_VALUE_LEN 10          /* "0x" + 16진수 8자리 */

#define FTL_OK          0
#define FTL_ERR_IO     -1         /* NAND 접근 실패 */
#define FTL_ERR_NOSPACE -2        /* 쓸 수 있는 블록이 없음 */
#define FTL_ERR_CORRUPT -3        /* CRC 불일치: 데이터 무결성 오류 */
#define FTL_ERR_CONFIG -4

typedef struct ftl_config {
    const char *device;           /* "/dev/mtd0" 또는 SIM 이미지 경로 */
    uint32_t first_block;         /* FTL이 쓸 영역 시작 블록 */
    uint32_t block_count;         /* 영역 블록 수 */
    uint32_t wl_threshold;        /* 정적 웨어 레벨링 임계값 (지우기 횟수 차이) */
} ftl_config_t;

typedef struct ftl ftl_t;

/* 환경 변수 SSD_NAND, SSD_NAND_FIRST, SSD_NAND_BLOCKS, SSD_WL_THRESHOLD 로 설정 */
void ftl_config_from_env(ftl_config_t *cfg);

int  ftl_mount(ftl_t **out, const ftl_config_t *cfg);
void ftl_unmount(ftl_t *f);

int  ftl_write(ftl_t *f, uint32_t lba, const char *value);
int  ftl_read(ftl_t *f, uint32_t lba, char *out /* FTL_VALUE_LEN + 1 */);
/* 영역 전체를 지운다. 블록별 지우기 횟수는 유지한다. */
int  ftl_format(ftl_t *f);
void ftl_print_stats(ftl_t *f, FILE *out);

#endif
