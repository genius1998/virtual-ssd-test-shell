#!/bin/sh
# 가상 SSD(ssd W/R/S/F) 단독 검증 스크립트 - 기존 회귀 테스트를 FTL 백엔드에 맞게 옮긴 것
# 사용법: 저장소 최상위 폴더에서  sh tests/test_ssd.sh
#        nandsim에서:              SSD_NAND=/dev/mtd0 sh tests/test_ssd.sh
. "$(dirname "$0")/common.sh"

# 1. 처음 상태: 한 번도 안 쓴 LBA는 0x00000000
check "초기값 읽기 (LBA 0)"            "0x00000000" "$(read_lba 0)"
check "초기 매핑 0개"                  "0 / 100"    "$(stat_of 'mapped lba')"

# 2. 정상 쓰기/읽기
check "W 3 종료 코드"                  "0"          "$(run W 3 0xAAAABBBB)"
check "R 3 값"                         "0xAAAABBBB" "$(read_lba 3)"
check "매핑 1개 (L2P)"                 "1 / 100"    "$(stat_of 'mapped lba')"
check "다른 LBA(4)는 그대로"           "0x00000000" "$(read_lba 4)"

# 3. 경계값
run W 0 0x11111111 >/dev/null; run W 99 0x99999999 >/dev/null
check "LBA 0 경계"                     "0x11111111" "$(read_lba 0)"
check "LBA 99 경계"                    "0x99999999" "$(read_lba 99)"
check "LBA 두 자리 0 패딩(07) 허용"     "0"          "$(run W 07 0x07070707)"
check "R 7 값"                         "0x07070707" "$(read_lba 7)"

# 4. 같은 LBA 반복 쓰기 후 마지막 값 유지 (NAND는 덮어쓰기 불가 -> 매번 새 페이지)
i=0; while [ $i -lt 30 ]; do ./ssd W 5 0xAAAABBBB; i=$((i+1)); done
./ssd W 5 0x12345678
check "30회 쓰기 후 덮어쓴 값"         "0x12345678" "$(read_lba 5)"
check "호스트 쓰기 횟수"               "35"         "$(stat_of host_writes)"

# 5. 프로세스 재실행 후 데이터 유지 (매 명령이 새 프로세스 -> 마운트 시 L2P 재구성)
check "재실행 후 LBA 3 유지"           "0xAAAABBBB" "$(read_lba 3)"

# 6. 비정상 입력: 종료 코드 1 + INVALID COMMAND, 저장 상태 변화 없음
./ssd S > before.txt
for args in "W 100 0x12345678" "R 100" "W -1 0x12345678" "R 007" "R a" \
            "W 3 0x123" "W 3 0xabcdffff" "W 3 0X12345678" "W 3 0x1234567G" \
            "X 3" "W 3" "R 3 0x12345678" "w 3 0x12345678" "S 1" "F 1" "WR 3"; do
    # shellcheck disable=SC2086
    check "거부: ssd $args" "1:INVALID COMMAND" "$(run $args):$(cat out.txt)"
done
./ssd S > after.txt
check "비정상 입력 후 FTL 상태 변화 없음" "same" "$(cmp -s before.txt after.txt && echo same || echo diff)"

# 7. 데이터 무결성: 저장된 페이지가 깨지면 CRC로 잡아낸다 (시뮬레이터 이미지에서만)
if [ -z "$SSD_NAND" ]; then
    ./ssd W 42 0xC0FFEE42
    off=$(grep -obUa "0xC0FFEE42" nand.img | head -n 1 | cut -d: -f1)
    printf 'X' | dd of=nand.img bs=1 seek=$((off + 5)) conv=notrunc 2>/dev/null
    check "깨진 페이지 읽기 -> 실패"      "1"   "$(run R 42)"
    check "오류 메시지"  "SSD READ FAILED: DATA INTEGRITY ERROR (CRC)" "$(cat err.txt)"
    check "다른 LBA는 정상"              "0xAAAABBBB" "$(read_lba 3)"
    ./ssd W 42 0x42424242
    check "다시 쓰면 복구"               "0x42424242" "$(read_lba 42)"
fi

# 8. 포맷
check "F 종료 코드"                    "0"          "$(run F)"
check "포맷 후 초기값"                 "0x00000000" "$(read_lba 3)"

summary
