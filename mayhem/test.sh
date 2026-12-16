#!/usr/bin/env bash
#
# mayhem/test.sh — RUN this repo's OWN functional test suite (already built by mayhem/build.sh).
# exit 0 = pass. EDIT per repo. PATCH-grade oracle: after an agent patches the source, the grader
# rebuilds (build.sh) then runs this. DELETE this file if the repo has no meaningful tests.
#
# IMPORTANT:
#  * Must assert BEHAVIOR/OUTPUT, not just exit status. The oracle has to check asserted values /
#    golden-output diffs / known-answer results — so a PATCH that "fixes" a bug by making the program
#    exit(0) (or any no-op) FAILS here. Running inputs and checking only "exit 0 / didn't crash" is
#    NOT a functional test (it's trivially reward-hackable) — use the project's real assertion suite.
#  * Do NOT build here — mayhem/build.sh already compiled the test suite (with the project's normal
#    flags). This script only RUNS the pre-built tests and reports counts. If the test runner is
#    missing, that's a build.sh bug — fail loudly rather than silently rebuilding.
#  * REQUIRED OUTPUT — a CTRF (https://ctrf.io) summary so Mayhem/the PATCH grader reads the counts:
#      - writes a CTRF JSON report to ${CTRF_REPORT:-$SRC/ctrf-report.json}, and
#      - prints a one-line `CTRF {...}` marker to stdout (same JSON, compact).
#    Only `results.summary` (with tests/passed/failed/pending/skipped/other) is required.
#    Use the emit_ctrf helper below; it computes tests = passed+failed+skipped and sets the exit
#    code (0 iff failed==0). Map your framework's output to passed/failed/skipped.
set -uo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH
: "${MAYHEM_JOBS:=$(nproc)}"   # build parallelism; env-overridable, falls back to nproc (use -j"$MAYHEM_JOBS")
cd "$SRC"

# emit_ctrf <tool> <passed> <failed> [skipped] [pending] [other]
# Writes a CTRF report (file + stdout `CTRF {...}` marker) and returns non-zero iff failed>0.
emit_ctrf() {
  local tool="$1" passed="$2" failed="$3" skipped="${4:-0}" pending="${5:-0}" other="${6:-0}"
  local tests=$(( passed + failed + skipped + pending + other ))
  cat > "${CTRF_REPORT:-$SRC/ctrf-report.json}" <<JSON
{
  "results": {
    "tool": { "name": "$tool" },
    "summary": {
      "tests": $tests,
      "passed": $passed,
      "failed": $failed,
      "pending": $pending,
      "skipped": $skipped,
      "other": $other
    }
  }
}
JSON
  printf 'CTRF {"results":{"tool":{"name":"%s"},"summary":{"tests":%d,"passed":%d,"failed":%d,"pending":%d,"skipped":%d,"other":%d}}}\n' \
    "$tool" "$tests" "$passed" "$failed" "$pending" "$skipped" "$other"
  [ "$failed" -eq 0 ]
}

# Known-answer tests of the two file commands on committed fixtures (mayhem/testdata/):
# each runs the oracle binary build.sh produced and asserts exact lines of the decoded report.
BIN="$SRC/DiscImageCreator-test"
[ -x "$BIN" ] || { echo "missing $BIN — mayhem/build.sh did not build it" >&2; emit_ctrf "dic-known-answer" 0 1; exit 1; }
WORK="$(mktemp -d "${TMPDIR:-/tmp}/dic-test.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
cp "$SRC/mayhem/testdata/track01_mcn.sub" "$WORK/t.sub"
cp "$SRC/mayhem/testdata/cd_1track.mds" "$WORK/t.mds"
head -c 50 "$SRC/mayhem/testdata/track01_mcn.sub" > "$WORK/short.sub"

passed=0 failed=0
check() { # check <name> <cmd...>
  local name="$1"; shift
  if "$@"; then passed=$((passed+1)); echo "PASS $name"; else failed=$((failed+1)); echo "FAIL $name"; fi
}
has() { grep -qF -- "$2" "$WORK/$1"; }

( cd "$WORK" && "$BIN" sub t.sub >sub.log 2>&1 ); sub_rc=$?
( cd "$WORK" && "$BIN" mds t.mds >mds.log 2>&1 ); mds_rc=$?
EMU="$SRC/DiscImageCreator-emu-test"
[ -x "$EMU" ] || { echo "missing $EMU — mayhem/build.sh did not build it" >&2; emit_ctrf "dic-known-answer" 0 1; exit 1; }
mkdir -p "$WORK/dvd" && cp "$SRC/mayhem/testdata/iso9660_udf.iso" "$WORK/dvd/disc.img"
( cd "$WORK/dvd" && "$EMU" dvd disc.img out.iso 4 >run.log 2>&1 )
mkdir -p "$WORK/bd" && cp "$SRC/mayhem/testdata/iso9660_udf.iso" "$WORK/bd/disc.img"
( cd "$WORK/bd" && "$EMU" bd disc.img out.iso 4 >run.log 2>&1 )
mkdir -p "$WORK/cd" && cp "$SRC/mayhem/testdata/iso9660_mode1.bin" "$WORK/cd/disc.img"
( cd "$WORK/cd" && "$EMU" cd disc.img out.bin 4 </dev/null >run.log 2>&1 )
( cd "$WORK" && "$BIN" sub short.sub >short.log 2>&1 ); short_rc=$?

check sub_exit_ok        test "$sub_rc" -eq 0
check sub_q_position     has t_subReadable.txt 'Q[410101000003000002030000]{ Data,      Copy NG,                  Track[01], Idx[01], RMSF[00:00:03], AMSF[00:02:03]}'
check sub_lba_count      test "$(grep -c '^LBA\[' "$WORK/t_subReadable.txt" 2>/dev/null)" = 5
check sub_mcn            has t_subReadable.txt 'MediaCatalogNumber [1234567890123]'
check sub_progress       has sub.log 'Parsing sub (Size)      480/     480'
check sub_too_short_fails test "$short_rc" -ne 0
check mds_exit_ok        test "$mds_rc" -eq 0
check mds_media_type     has t_mdsReadable.txt 'Media Type: 0 (CD-DA or CD-ROM)'
check mds_session_start  has t_mdsReadable.txt 'Session Start Sector: -150'
check mds_track_point    has t_mdsReadable.txt 'Point: 01 (01) Track 1, AMSF 00:02:00 (LBA[000000, 0000000])'
check mds_index1         has t_mdsReadable.txt 'Number of sectors with Index 1: 1000'
check mds_filename       has t_mdsReadable.txt 'Filename string: *.mdf'
check dvd_iso_dumped     cmp -s "$WORK/dvd/disc.img" "$WORK/dvd/out.iso"
check dvd_volume_id      has dvd/out_volDesc.txt 'Volume Identifier: MAYHEMDVD'
check dvd_volume_size    has dvd/out_volDesc.txt 'Volume Space Size: 430'
check dvd_pfi_end        has dvd/out_disc.txt 'EndDataSector:  197037 (0x301ad)'
check dvd_dir_record     grep -q 'HELLO.TXT;1' "$WORK/dvd/out_mainInfo.txt"
check bd_iso_dumped      cmp -s "$WORK/bd/disc.img" "$WORK/bd/out.iso"
check bd_toc             has bd/out_disc.txt 'Data Track  1, LBA        0 -      429, Length      430'
check bd_di_unit         has bd/out_disc.txt 'DiscTypeIdentifier: BDO'
check bd_volume_id       has bd/out_volDesc.txt 'Volume Identifier: MAYHEMDVD'
# The first 205 raw sectors (the ISO9660 structures and files) come back byte-identical.
check cd_bin_dumped      cmp -s -n 482160 "$WORK/cd/disc.img" "$WORK/cd/out.bin"
check cd_cue             has cd/out.cue 'TRACK 01 MODE1/2352'
check cd_toc             has cd/out_disc.txt 'Data Track  1, LBA        0 -      429, Length      430'
check cd_volume_id       has cd/out_volDesc.txt 'Volume Identifier: MAYHEMDVD'
check cd_subq            grep -q 'Track\[01\], Idx\[01\], RMSF\[00:00:10\], AMSF\[00:02:10\]' "$WORK/cd/out_subReadable.txt"

emit_ctrf "dic-known-answer" "$passed" "$failed"
