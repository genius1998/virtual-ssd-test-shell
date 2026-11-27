# v2: nandsim 위의 페이지 매핑 FTL

v1은 `nand.txt` 한 파일을 통째로 다시 쓰는 구조라 NAND의 제약(덮어쓰기 불가, 블록 단위 지우기)이 없었다.
v2는 저장 매체를 Linux `nandsim`(`/dev/mtd0`)으로 바꾸고, 그 위에 NAND 접근 계층과 페이지 매핑 FTL을 올렸다.
Test Shell 명령(`write`, `read`, `fullwrite`, `fullread`, `testapp1`, `testapp2`)과 출력은 그대로라서
v1의 테스트 스크립트가 그대로 회귀 테스트가 된다.

## 1. 계층 구조

```
TestShell (호스트)          write/read/fullwrite/fullread/testapp1~3/stats
   │ system("ssd W 3 0x...")
ssd.c (호스트 인터페이스)    인자 검증, W/R/S/F 명령, result.txt
   │
ftl.c (FTL)                 L2P, 무효 페이지, GC, 웨어 레벨링, 배드 블록, CRC
   │ read_page / program_page / erase_block / is_bad / mark_bad
nand.c (NAND 접근 계층)
   ├─ MTD 백엔드  : /dev/mtd0  (MEMGETINFO, MEMERASE, MEMGETBADBLOCK, MEMSETBADBLOCK, pread/pwrite)
   └─ SIM 백엔드  : nand.img   (지우기 전 재프로그램 금지, 배드 블록·고장 주입)
```

`SSD_NAND` 환경 변수로 백엔드를 고른다. `/dev/mtd`로 시작하면 MTD, 아니면 이미지 파일 경로(기본 `nand.img`).
SIM 백엔드는 nandsim이 없는 환경(CI, Windows)에서 같은 FTL 코드를 돌리고, 고장을 원하는 시점에 주입하기 위한 것이다.

## 2. NAND 배치

nandsim 설정(사용자 VM): `0x20 0xaa 0x00 0x15` → 256MiB, 블록 2048개 × 128KiB, 페이지 2048B, OOB 64B, 블록당 64페이지.

FTL은 장치 전체가 아니라 `SSD_NAND_FIRST`부터 `SSD_NAND_BLOCKS`개 블록(기본 0번부터 8개 = 1MiB)만 쓴다.
LBA가 100개뿐이라 영역을 작게 잡아야 GC와 웨어 레벨링이 실제로 돈다.

| 페이지 | 내용 |
|---|---|
| page 0 | 블록 헤더: 매직 `FTLB`, 지우기 횟수(EC), CRC. 지운 직후 기록 (UBI의 EC 헤더와 같은 방식) |
| page 1~63 | 데이터 페이지: 메타데이터 + 값, 나머지는 0xFF |

데이터 페이지 앞부분 48바이트:

| 필드 | 용도 |
|---|---|
| `magic` | `FTLD` |
| `lba` | 이 페이지가 담은 LBA (역매핑) |
| `seq` | 전역 프로그램 순번. 같은 LBA가 여러 페이지에 있으면 큰 쪽이 최신 |
| `host`, `gc_runs`, `wl_runs` | 누적 통계. 마운트 시 최댓값으로 복원 → WAF 계산 |
| `meta_crc` | 위 필드 보호. 깨지면 그 페이지는 마운트 시 무시 |
| `value[12]` | `0x` + 16진수 8자리 |
| `data_crc` | 값 보호. 읽을 때 불일치면 `DATA INTEGRITY ERROR (CRC)` |

메타데이터를 OOB가 아닌 데이터 영역에 둔 이유: nandsim의 소프트웨어 ECC가 OOB 일부를 쓰고,
MTD char 장치의 OOB 쓰기 방식(raw/auto)이 커널 버전마다 달라 실수하기 쉽다.
데이터 영역에 두면 MTD ECC가 메타데이터까지 보호한다.

## 3. FTL 동작

### 쓰기 (`ftl_write`)
1. 현재 블록(active)의 다음 빈 페이지에 새 값을 프로그램한다. 같은 LBA라도 제자리에 쓰지 않는다.
2. L2P[lba]를 새 페이지로 바꾸고, 이전 페이지는 무효 처리(블록의 유효 페이지 수 -1).
3. active 블록이 다 차면 새 블록을 할당한다. 빈 블록이 1개 이하이면 먼저 GC.

### 마운트 (매 실행마다)
`ssd`는 명령 하나마다 새로 실행되므로 매핑 테이블을 NAND에서 다시 만든다.
1. 블록마다 `MEMGETBADBLOCK` → 배드면 제외
2. page 0 헤더가 없으면 "지운 뒤 사용할 블록"(처음 쓰는 블록이나 `nandwrite` 테스트 흔적)
3. 헤더가 있으면 page 1부터 메타데이터를 읽어 첫 0xFF 페이지에서 멈춤 → 쓰기 위치
4. LBA마다 `seq`가 가장 큰 페이지를 L2P에 등록, 유효 페이지 수 재계산
5. 가장 최근에 쓰던 블록에 빈 페이지가 남아 있으면 이어서 쓴다

영역 8블록 × 64페이지 = 512번의 짧은 읽기라 실행마다 해도 부담이 적다.

### GC
- 시작 조건: 빈 블록 ≤ 1 (1개는 GC 복사용 예비)
- 희생 블록: 유효 페이지가 가장 적은 블록 (greedy). 같으면 EC가 낮은 쪽
- 유효 페이지를 active 블록으로 복사 → 희생 블록 지우기 → 헤더(EC+1) 기록
- 복사가 끝난 뒤에만 지우므로, 중간에 끊겨도 마운트 시 `seq`가 큰 사본이 살아남는다

### 웨어 레벨링
- 동적: 빈 블록 중 EC가 가장 낮은 블록부터 할당
- 정적: GC 시작 시 (최대 EC − 사용 중 블록의 최소 EC) > `SSD_WL_THRESHOLD`(기본 10)이면,
  오래 안 바뀐 데이터가 붙잡고 있는 EC 낮은 블록을 희생 블록으로 골라 옮긴다

### 배드 블록
| 상황 | 처리 |
|---|---|
| 공장 배드 (`MEMGETBADBLOCK`) | 마운트 시 제외 |
| 지우기 실패 (`MEMERASE` EIO) | `MEMSETBADBLOCK`으로 표시, 다음 빈 블록 사용 |
| 프로그램 실패 (`pwrite` EIO) | 그 블록의 유효 페이지를 다른 블록으로 옮기고(재매핑) 배드 표시, 쓰기 재시도 |

## 4. 명령

| 명령 | 설명 |
|---|---|
| `ssd W 3 0xAAAABBBB` / `ssd R 3` | v1과 같음 (`R`은 `result.txt`) |
| `ssd S` | 통계: host/nand writes, WAF, GC 횟수, EC 최소/최대/평균, 배드 블록, 블록별 표 |
| `ssd F` | FTL 영역 포맷 (EC는 유지) |
| Test Shell `testapp3` | 핫(80%: LBA 0~9)/콜드 무작위 덮어쓰기 2000회, 500회마다 전체 100개 비교 |
| Test Shell `stats` | `ssd S` 출력 |

| 환경 변수 | 기본값 | 설명 |
|---|---|---|
| `SSD_NAND` | `nand.img` | `/dev/mtd0` 또는 SIM 이미지 경로 |
| `SSD_NAND_FIRST` | 0 | FTL 영역 시작 블록 |
| `SSD_NAND_BLOCKS` | 8 | FTL 영역 블록 수 (최소 4) |
| `SSD_WL_THRESHOLD` | 10 | 정적 웨어 레벨링 임계값 |
| `SSD_BIN`, `SSD_WORKDIR` | `./ssd`, `.` | Test Shell이 실행할 ssd 경로와 작업 폴더 |

## 5. VM(nandsim)에서 빌드와 실행

```sh
# 0) nandsim 준비 (이미 했다면 생략)
sudo modprobe nandsim first_id_byte=0x20 second_id_byte=0xaa third_id_byte=0x00 fourth_id_byte=0x15
cat /proc/mtd                       # mtd0: 10000000 00020000 "NAND simulator partition 0"
sudo chmod a+rw /dev/mtd0           # sudo 없이 실행하려고 (재부팅/재적재 시 다시)

# 1) 빌드
sudo apt install -y build-essential  # gcc, make
git clone https://github.com/genius1998/virtual-ssd-test-shell.git
cd virtual-ssd-test-shell
git checkout feature/nandsim-ftl     # (브랜치로 올린 경우)
make

# 2) nandsim 위에서 직접 사용
export SSD_NAND=/dev/mtd0
./build/ssd F                        # FTL 영역(블록 0~7) 포맷
./build/ssd W 3 0xAAAABBBB
./build/ssd R 3 && cat result.txt
./build/ssd S

# 3) Test Shell
SSD_BIN=$PWD/build/ssd SSD_WORKDIR=$PWD ./build/TestShell
>> fullwrite 0xABCDFFFF
>> testapp1
>> testapp2
>> testapp3
>> stats
>> exit

# 4) 회귀 테스트 (v1 테스트를 nandsim 위에서) - FTL 영역을 포맷하고 시작함
SSD_NAND=/dev/mtd0 make test-regression

# 5) FTL 기능 테스트 (SIM 백엔드 + 고장 주입)
make test-ftl
```

### nandsim으로 고장 주입
SIM 백엔드의 고장 주입은 nandsim 모듈 파라미터와 같은 의미로 맞췄다. 실제 장치에서 재현하려면 모듈을 다시 올린다.

```sh
sudo rmmod nandsim
# 블록 2, 5 공장 배드 / 블록 3은 지우기 2회 뒤 실패 / 페이지 94(블록 1의 30번째)는 쓰기 5회 뒤 실패
sudo modprobe nandsim first_id_byte=0x20 second_id_byte=0xaa third_id_byte=0x00 fourth_id_byte=0x15 \
     badblocks=2,5 weakblocks=3:2 weakpages=94:5
sudo chmod a+rw /dev/mtd0
export SSD_NAND=/dev/mtd0
./build/ssd F
for r in $(seq 1 12); do for l in $(seq 0 99); do ./build/ssd W $l $(printf '0x%08X' $((r*1000+l))); done; done
./build/ssd S                        # bad_blocks 에 2 3 5 ... 가 보이고 데이터는 그대로여야 함
```

| SIM 환경 변수 | nandsim 파라미터 | 의미 |
|---|---|---|
| `SSD_SIM_BADBLOCKS=2,5` | `badblocks=2,5` | 공장 배드 블록 |
| `SSD_SIM_WEAKBLOCKS=3:2` | `weakblocks=3:2` | 블록 3은 지우기 2회 뒤 실패 |
| `SSD_SIM_PROGFAIL=1:30` | `weakpages=<페이지>:<횟수>` | 블록 1 페이지 30 프로그램 실패 |

## 6. 결과 지표 (속도 제외: nandsim에는 타이밍 모델이 없음)

측정 환경: Ubuntu 22.04 VirtualBox VM, kernel 6.8.0, nandsim 256MiB (`0x20 0xaa 0x00 0x15`), FTL 영역 블록 0~7.

### 회귀 테스트 (v1 테스트를 `/dev/mtd0` 위에서)
| 테스트 | 결과 |
|---|---|
| `SSD_NAND=/dev/mtd0 sh tests/test_ssd.sh` | 32/32 PASS (CRC 손상 4항목은 SIM 전용이라 제외) |
| `SSD_NAND=/dev/mtd0 sh tests/test_testshell.sh` | Test Shell 시나리오 23줄 출력 일치 (14.2초) |
| `ssd R 0` 1회 (마운트 스캔 포함) | 16ms |

### testapp3: 핫/콜드 무작위 덮어쓰기 2000회, 500회마다 100개 LBA 전체 비교
| 조건 | 무결성 | host / NAND writes | WAF | GC | 지우기 횟수 (min / max / avg) |
|---|---|---|---|---|---|
| 정상 블록 8개 | PASS (불일치 0) | 2000 / 2195 | **1.097** | 28회 | 11 / 12 / 11.50 |
| 배드 3개 (`badblocks=2,5 weakblocks=3:2`) | PASS (불일치 0) | 2000 / 2630 | **1.315** | 39회 | 8 / 9 / 8.40 |

- 배드 블록: 블록 2, 5는 공장 배드로 마운트 때 제외했고, 블록 3은 지우기 2회 뒤 `MEMERASE`가 실패해 `MEMSETBADBLOCK`으로 표시한 뒤 다른 블록으로 계속 동작했다.
- 쓸 수 있는 블록이 8개에서 5개로 줄면 GC가 더 자주, 더 많은 유효 페이지를 안고 돌아 WAF가 1.097에서 1.315로 오른다 (오버프로비저닝 감소의 영향).
- 지우기 횟수 차이는 두 경우 모두 1로, 동적 웨어 레벨링(EC 낮은 빈 블록 우선)만으로 고르게 분산됐다.
- 같은 시나리오를 SIM 백엔드에서 돌린 결과와 숫자가 완전히 같다 (FTL 동작이 백엔드와 무관하게 결정적임을 확인).

### SIM 백엔드에서만 확인한 것 (`make test-ftl`)
| 항목 | 결과 |
|---|---|
| 순차 덮어쓰기 600회 WAF | 1.000 (블록이 통째로 무효가 되어 GC 복사 0) |
| 정적 웨어 레벨링 (콜드 100개 + LBA 0~3에 3000회) | 지우기 횟수 max−min: WL 끔 9 → WL 켬(임계값 4) 2 |
| 프로그램 실패 (블록 1 페이지 30) | 유효 페이지 재매핑 후 배드 처리, 데이터 일치 |
| 페이지 데이터 손상 | `DATA INTEGRITY ERROR (CRC)`로 검출 |

## 7. 한계
- LBA 100개, LBA당 값 10바이트라 페이지(2KiB)를 거의 비워 둔다. 실제 FTL은 4KiB 섹터 여러 개를 한 페이지에 모은다.
- 매핑 테이블 체크포인트 없이 매번 전체 스캔으로 복원한다. 영역이 커지면 마운트 시간이 늘어난다.
- 메타데이터 CRC가 깨진 페이지는 무시되므로, 그 페이지가 최신 사본이었다면 이전 값이 보일 수 있다.
- 읽기 방해(read disturb), 데이터 보존(retention) 관리, 읽기 재시도는 없다.
- 전원 차단 중 지우기·프로그램이 끊기는 경우는 설계로 대비했지만 nandsim에서 실제로 재현하지는 않았다.
- nandsim `weakpages`로 프로그램 실패를 재현하는 실험과 정적 웨어 레벨링 실험은 아직 VM에서 돌리지 않았다.
