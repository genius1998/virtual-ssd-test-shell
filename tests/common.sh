# 테스트 공통: 빌드 + 임시 작업 폴더
# SSD_NAND를 지정하지 않으면 작업 폴더의 nand.img(NAND 시뮬레이터)를 쓴다.
# SSD_NAND=/dev/mtd0 처럼 지정하면 그 장치의 FTL 영역을 포맷하고 시작한다.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

make -s -C "$ROOT" all >/dev/null || { echo "BUILD FAILED"; exit 1; }
cp "$ROOT/build/ssd" "$ROOT/build/TestShell" "$WORK/" || exit 1
cd "$WORK" || exit 1

if [ -n "$SSD_NAND" ]; then
    echo "# backend: $SSD_NAND (blocks ${SSD_NAND_FIRST:-0}..+${SSD_NAND_BLOCKS:-8}) - formatting"
    ./ssd F || { echo "FORMAT FAILED (권한? sudo chmod a+rw $SSD_NAND)"; exit 1; }
fi

pass=0; fail=0
check() { # check <이름> <기대값> <실제값>
    if [ "$2" = "$3" ]; then echo "PASS  $1"; pass=$((pass+1))
    else echo "FAIL  $1 (expected: $2, actual: $3)"; fail=$((fail+1)); fi
}
run()  { ./ssd "$@" >out.txt 2>err.txt; echo $?; }
read_lba() { ./ssd R "$1" >/dev/null 2>&1 && cat result.txt; }
stat_of() { ./ssd S | sed -n "s/^$1 *: *//p"; }
summary() {
    echo "----"
    echo "TOTAL: $((pass+fail))  PASS: $pass  FAIL: $fail"
    [ $fail -eq 0 ]
}
