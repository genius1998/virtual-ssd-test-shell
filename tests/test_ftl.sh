#!/bin/sh
# FTL 기능 검증: GC / WAF, 웨어 레벨링, 배드 블록(공장·지우기 실패·프로그램 실패), 에이징
# 사용법: 저장소 최상위 폴더에서  sh tests/test_ftl.sh
# 고장 주입을 쓰므로 NAND 시뮬레이터 전용이다. (nandsim에서는 모듈 파라미터로 같은 실험 가능: README 참고)
unset SSD_NAND
. "$(dirname "$0")/common.sh"

# 같은 LBA 집합에 값을 쓰고, 마지막에 쓴 값을 기대값 파일(exp/LBA)에 남긴다
mkdir -p exp
wr() { ./ssd W "$1" "$2" || { echo "write failed: W $1 $2"; exit 1; }; echo "$2" > "exp/$1"; }
verify_all() { # 기대값과 다른 LBA 수
    n=0
    for f in exp/*; do
        l=${f#exp/}
        [ "$(read_lba "$l")" = "$(cat "$f")" ] || n=$((n+1))
    done
    echo $n
}
hex() { printf '0x%08X' "$1"; }
fresh() { rm -f nand.img exp/*; }
gt() { awk -v a="$1" -v b="$2" 'BEGIN { exit !(a > b) }' && echo yes || echo no; }
ec_gap() { ./ssd S | sed -n 's/^erase_count.*min \([0-9]*\), max \([0-9]*\).*/\2 \1/p' | awk '{print $1-$2}'; }

# 1. 전체 쓰기 반복: 순차 덮어쓰기는 블록 단위로 통째로 무효가 되므로 GC 복사가 거의 없다
fresh
for r in 1 2 3 4 5 6; do l=0; while [ $l -lt 100 ]; do wr $l "$(hex $((r * 1000 + l)))"; l=$((l+1)); done; done
check "순차 600회 쓰기 후 데이터 일치"   "0"   "$(verify_all)"
check "GC 동작"                         "yes" "$(gt "$(stat_of gc_runs | cut -d' ' -f1)" 0)"
echo "      순차 쓰기 WAF = $(stat_of waf)"

# 2. 핫/콜드 무작위 덮어쓰기: GC가 유효 페이지를 복사하므로 WAF > 1
fresh
l=0; while [ $l -lt 100 ]; do wr $l "$(hex $l)"; l=$((l+1)); done
i=1; s=12345
while [ $i -le 2000 ]; do
    s=$(( (s * 1103515245 + 12345) % 2147483648 ))
    if [ $(( (s >> 16) % 10 )) -lt 8 ]; then l=$(( (s >> 8) % 10 )); else l=$(( (s >> 8) % 100 )); fi
    wr $l "$(hex $(( s % 4294967296 )))"
    i=$((i+1))
done
check "무작위 2000회 쓰기 후 데이터 일치" "0"   "$(verify_all)"
check "WAF > 1 (GC 복사 발생)"           "yes" "$(gt "$(stat_of waf)" 1.0)"
echo "      무작위 쓰기 WAF = $(stat_of waf), $(stat_of erase_count)"

# 3. 웨어 레벨링: 콜드 데이터 100개를 깔고 LBA 0~3만 계속 쓴다
wl_run() { # $1 = 임계값
    fresh
    l=0; while [ $l -lt 100 ]; do wr $l "$(hex $l)"; l=$((l+1)); done
    i=0; while [ $i -lt 3000 ]; do wr $((i % 4)) "$(hex $i)"; i=$((i+1)); done
}
SSD_WL_THRESHOLD=100000 wl_run; gap_off=$(SSD_WL_THRESHOLD=100000 ec_gap)
check "WL 끔: 데이터 일치"              "0"   "$(verify_all)"
SSD_WL_THRESHOLD=4 wl_run; gap_on=$(SSD_WL_THRESHOLD=4 ec_gap)
check "WL 켬: 데이터 일치"              "0"   "$(verify_all)"
check "WL 켬: 지우기 횟수 차이 <= 임계값+1" "yes" "$(gt 6 "$gap_on")"
check "WL 켬이 끔보다 고르게 닳음"       "yes" "$(gt "$gap_off" "$gap_on")"
echo "      지우기 횟수 max-min: WL 끔 $gap_off, WL 켬(임계값 4) $gap_on"

# 4. 공장 배드 블록: 처음부터 쓰지 않는다
fresh
export SSD_SIM_BADBLOCKS="2,5"
i=0; while [ $i -lt 700 ]; do wr $((i % 100)) "$(hex $i)"; i=$((i+1)); done
check "공장 배드 2개 인식"              "2 2 5" "$(stat_of bad_blocks)"
check "배드 블록 제외하고 데이터 일치"    "0"   "$(verify_all)"
check "배드 블록은 지우지 않음"          "0 0" "$(./ssd S | awk '$1==2 || $1==5 {print $3}' | xargs)"
unset SSD_SIM_BADBLOCKS

# 5. 지우기 실패(weak block): 블록 3은 지우기 2회 뒤 실패 -> 배드 처리 후 계속 동작
fresh
export SSD_SIM_WEAKBLOCKS="3:2"
i=0; while [ $i -lt 1200 ]; do wr $((i % 100)) "$(hex $i)"; i=$((i+1)); done
check "지우기 실패 블록 배드 처리"       "1 3" "$(stat_of bad_blocks)"
check "지우기 실패 후 데이터 일치"       "0"   "$(verify_all)"
unset SSD_SIM_WEAKBLOCKS

# 6. 프로그램 실패: 블록 1 페이지 30 쓰기 실패 -> 이미 쓴 유효 페이지를 옮기고 배드 처리
fresh
export SSD_SIM_PROGFAIL="1:30"
i=0; while [ $i -lt 300 ]; do wr $((i % 100)) "$(hex $((i + 7)))"; i=$((i+1)); done
check "프로그램 실패 블록 배드 처리"     "1 1" "$(stat_of bad_blocks)"
check "재매핑 후 데이터 일치"            "0"   "$(verify_all)"
unset SSD_SIM_PROGFAIL

# 7. Test Shell testapp3 (에이징 무결성) + stats
fresh
export SSD_BIN="$WORK/ssd" SSD_WORKDIR="$WORK"
printf 'testapp3\nstats\nexit\n' | ./TestShell > shell.txt
check "testapp3"                       "TestApp3: PASS" "$(grep -o 'TestApp3: [A-Z]*' shell.txt)"
check "stats 출력"                     "1" "$(grep -c '^waf' shell.txt)"
grep -E '^(host_writes|nand_writes|waf|gc_runs|erase_count)' shell.txt | sed 's/^/      /'

summary
