/*
 * nand.h - NAND 접근 계층 (NAND Access Layer)
 *
 * FTL은 이 인터페이스만 사용한다. 실제 장치는 두 가지 백엔드 중 하나다.
 *   - MTD 백엔드  : Linux nandsim 등 /dev/mtdN (MEMGETINFO, MEMERASE,
 *                   MEMGETBADBLOCK, MEMSETBADBLOCK ioctl + pread/pwrite)
 *   - SIM 백엔드  : 이미지 파일로 NAND 규칙을 흉내 내는 시뮬레이터
 *                   (지우기 전 재프로그램 금지, 배드 블록, 고장 주입)
 *
 * 주소는 (block, page) 단위다. 블록 번호는 장치 전체 기준이다.
 */
#ifndef NAND_H
#define NAND_H

#include <stddef.h>
#include <stdint.h>

/* 반환값 */
#define NAND_OK      0
#define NAND_EIO    -1   /* 프로그램/지우기 실패: 블록을 배드로 처리해야 함 */
#define NAND_ERR    -2   /* 인자 오류, 규칙 위반, 시스템 오류 */

typedef struct nand_geo {
    uint32_t page_size;        /* 바이트 (nandsim: 2048) */
    uint32_t pages_per_block;  /* (nandsim: 64) */
    uint32_t block_count;      /* 장치 전체 블록 수 (nandsim 256MiB: 2048) */
    uint32_t oob_size;         /* 정보 표시용 */
} nand_geo_t;

typedef struct nand nand_t;

/* spec이 "/dev/mtd"로 시작하면 MTD, 아니면 SIM 이미지 파일 경로 */
nand_t *nand_open(const char *spec, nand_geo_t *geo);
void    nand_close(nand_t *n);
const char *nand_backend_name(const nand_t *n);

/* len <= page_size. 페이지 앞부분만 읽을 수 있다. */
int nand_read_page(nand_t *n, uint32_t blk, uint32_t pg, void *buf, size_t len);
/* 페이지 전체(page_size 바이트)를 프로그램 */
int nand_program_page(nand_t *n, uint32_t blk, uint32_t pg, const void *buf);
int nand_erase_block(nand_t *n, uint32_t blk);
/* 1: 배드, 0: 정상, NAND_ERR: 오류 */
int nand_is_bad(nand_t *n, uint32_t blk);
int nand_mark_bad(nand_t *n, uint32_t blk);

#endif
