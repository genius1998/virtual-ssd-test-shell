/*
 * ssd.c - 가상 SSD 명령 처리 (호스트 인터페이스)
 *
 * 명령 형식은 이전과 같다.
 *   ssd W [LBA] [VALUE]   쓰기
 *   ssd R [LBA]           읽기 -> result.txt
 * 추가 명령
 *   ssd S                 FTL 통계 (WAF, 지우기 횟수 분포, 배드 블록)
 *   ssd F                 FTL 영역 포맷 (지우기 횟수는 유지)
 *
 * 저장 매체는 nand.txt 대신 NAND 접근 계층(nand.c) 위의 FTL(ftl.c)이다.
 *   SSD_NAND=/dev/mtd0     Linux nandsim (MTD 장치)
 *   SSD_NAND=nand.img      NAND 시뮬레이터 이미지 (기본값, 없으면 생성)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "ftl.h"

#define SSD_SIZE FTL_LBA_COUNT
#define VALUE_SIZE 11

#define RESULT_FILE "result.txt"

/* LBA 문자열 검증: 0 ~ 99 */
int validLBA(const char *str)
{
    int i;
    int value = 0;

    if (str == NULL || str[0] == '\0')
        return 0;

    if (strlen(str) > 2)
        return 0;

    for (i = 0; str[i] != '\0'; i++) {
        if (!isdigit((unsigned char)str[i]))
            return 0;

        value = value * 10 + (str[i] - '0');
    }

    return value >= 0 && value < SSD_SIZE;
}

/* 데이터 형식 검증: 0x + 8자리 대문자 HEX */
int validValue(const char *value)
{
    int i;

    if (value == NULL || strlen(value) != 10)
        return 0;

    if (value[0] != '0' || value[1] != 'x')
        return 0;

    for (i = 2; i < 10; i++) {
        if (!((value[i] >= '0' && value[i] <= '9') ||
              (value[i] >= 'A' && value[i] <= 'F')))
            return 0;
    }

    return 1;
}

/* Read 결과를 result.txt에 기록 */
int saveResult(const char *value)
{
    FILE *fp;

    fp = fopen(RESULT_FILE, "w");

    if (fp == NULL)
        return 0;

    if (fprintf(fp, "%s\n", value) < 0) {
        fclose(fp);
        return 0;
    }

    if (fclose(fp) != 0)
        return 0;

    return 1;
}

static const char *ftlError(int r)
{
    switch (r) {
    case FTL_ERR_NOSPACE: return "NO FREE BLOCK";
    case FTL_ERR_CORRUPT: return "DATA INTEGRITY ERROR (CRC)";
    case FTL_ERR_CONFIG:  return "CONFIG ERROR";
    default:              return "NAND IO ERROR";
    }
}

int main(int argc, char *argv[])
{
    ftl_config_t cfg;
    ftl_t *ftl;
    char value[VALUE_SIZE];
    int lba = 0;
    int r;
    char cmd;

    /* 명령행 인자 검증 */
    if (argc < 2 || argc > 4 || strlen(argv[1]) != 1) {
        printf("INVALID COMMAND\n");
        return 1;
    }
    cmd = argv[1][0];

    if (cmd == 'W') {
        if (argc != 4 || !validLBA(argv[2]) || !validValue(argv[3])) {
            printf("INVALID COMMAND\n");
            return 1;
        }
    }
    else if (cmd == 'R') {
        if (argc != 3 || !validLBA(argv[2])) {
            printf("INVALID COMMAND\n");
            return 1;
        }
    }
    else if (cmd == 'S' || cmd == 'F') {
        if (argc != 2) {
            printf("INVALID COMMAND\n");
            return 1;
        }
    }
    else {
        printf("INVALID COMMAND\n");
        return 1;
    }

    if (cmd == 'W' || cmd == 'R')
        lba = atoi(argv[2]);

    ftl_config_from_env(&cfg);
    r = ftl_mount(&ftl, &cfg);
    if (r != FTL_OK) {
        fprintf(stderr, "FTL MOUNT FAILED: %s\n", ftlError(r));
        return 1;
    }

    r = FTL_OK;
    if (cmd == 'W') {
        r = ftl_write(ftl, (uint32_t)lba, argv[3]);
        if (r != FTL_OK)
            fprintf(stderr, "SSD WRITE FAILED: %s\n", ftlError(r));
    }
    else if (cmd == 'R') {
        r = ftl_read(ftl, (uint32_t)lba, value);
        if (r != FTL_OK)
            fprintf(stderr, "SSD READ FAILED: %s\n", ftlError(r));
        else if (!saveResult(value)) {
            fprintf(stderr, "SSD READ FAILED\n");
            r = FTL_ERR_IO;
        }
    }
    else if (cmd == 'S') {
        ftl_print_stats(ftl, stdout);
    }
    else {
        r = ftl_format(ftl);
        if (r != FTL_OK)
            fprintf(stderr, "FORMAT FAILED: %s\n", ftlError(r));
    }

    ftl_unmount(ftl);
    return r == FTL_OK ? 0 : 1;
}
