#!/usr/bin/env bash
# mayhem/build.sh — builds the DiscImageCreator CLI with upstream's own makefile, three ways:
#   1) /mayhem/DiscImageCreator-emu : afl-clang-fast + $SANITIZER_FLAGS + DWARF 3, linked with an
#      emulated SCSI drive (mayhem/emu_drive.cc) — the AFL target for `dvd`, `bd` and `cd`.
#   1c) /mayhem/{sub,mds}-fuzzer (+ -standalone) : clang + $SANITIZER_FLAGS + libFuzzer, the CLI's
#      main() driven by mayhem/cli_file_fuzzer.cc — the targets for the `sub` and `mds` commands.
#   1d) /mayhem/ifo-fuzzer (+ -standalone) : same objects, mayhem/ifo_fuzzer.cc calls AnalyzeIfoFile.
#   2) /mayhem/DiscImageCreator-test, -emu-test : plain clang, the project's normal debug flags —
#      the oracle binaries mayhem/test.sh runs.
# The makefile builds objects in-tree, so each flavour starts with `make clean-objs` (no object of
# one flavour can leak into the other) and the objects are removed at the end.
set -euo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH
: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${CC:=clang}" ; : "${CXX:=clang++}" ; : "${LIB_FUZZING_ENGINE:=-fsanitize=fuzzer}"
: "${STANDALONE_FUZZ_MAIN:=/opt/mayhem/StandaloneFuzzTargetMain.c}"
: "${MAYHEM_JOBS:=$(nproc)}"
: "${COVERAGE_FLAGS=}"
: "${SRC:=/mayhem}"
cd "$SRC/DiscImageCreator"
# The CLI reads its data files (drive offsets, the redump dat) from beside its binary.
cp ../Release_ANSI/driveOffset.txt ../Release_ANSI/default.dat "$SRC/"

LIBS="-lz -lcrypto -lssl"
# DEBUG=1 is upstream's switch for "-O0 -g" without the GCC-13-only warning flags (clang rejects
# several of them). -gdwarf-3 comes first on the command line; the later -g keeps version 3.

# 1) Fuzz build (AFL++ instrumentation, ASan+UBSan halting, LSan off).
# CLASSIC instrumentation hashes every edge into the standard 64 KiB AFL map. The default PCGUARD
# mode gives this program a 175k-entry map, which Mayhem's AFL runtime does not size for: edges past
# 64K land outside the shared map, so runs crashed on every input or recorded ~30 edges.
export AFL_LLVM_INSTRUMENT=CLASSIC
LSAN_OBJ="$SRC/mayhem/lsan_off.o"
afl-clang-fast++ $SANITIZER_FLAGS $DEBUG_FLAGS -c "$SRC/mayhem/lsan_off.cc" -o "$LSAN_OBJ"
LSAN_OBJ_LF="$SRC/mayhem/lsan_off_lf.o"
$CXX $SANITIZER_FLAGS $DEBUG_FLAGS -c "$SRC/mayhem/lsan_off.cc" -o "$LSAN_OBJ_LF"
# Linked with the emulated SCSI drive (mayhem/emu_drive.cc wraps libc ioctl's SG_IO path)
# -> /mayhem/DiscImageCreator-emu, the fuzz target for `dvd|bd|cd <image> out 4`.
make clean-objs >/dev/null
EMU_OBJ="$SRC/mayhem/emu_drive.o"
afl-clang-fast++ $SANITIZER_FLAGS $DEBUG_FLAGS -c "$SRC/mayhem/emu_drive.cc" -o "$EMU_OBJ"
rm -f "$SRC/DiscImageCreator-emu" "$SRC/DiscImageCreator-afl"
AFL_QUIET=1 make -j"$MAYHEM_JOBS" DEBUG=1 \
  CC="afl-clang-fast $SANITIZER_FLAGS $DEBUG_FLAGS" \
  CXX="afl-clang-fast++ $SANITIZER_FLAGS $DEBUG_FLAGS" \
  LDFLAGS="-Wl,--wrap=ioctl" LDLIBS="$LIBS $LSAN_OBJ $EMU_OBJ" TARGET="$SRC/DiscImageCreator-emu"
rm -f "$EMU_OBJ"
unset AFL_LLVM_INSTRUMENT

# 1c) libFuzzer build for the `sub` and `mds` file commands: the project with $SANITIZER_FLAGS +
#     fuzzer-no-link coverage; DiscImageCreator.cpp again with -Dmain=dic_main so the harness
#     (mayhem/cli_file_fuzzer.cc) can call the CLI's own main() on a file named fuzz.sub / fuzz.mds.
#     Each harness is linked twice: the libFuzzer binary and its -standalone reproducer.
make clean-objs >/dev/null
LF_CC="$CC $SANITIZER_FLAGS $DEBUG_FLAGS -fsanitize=fuzzer-no-link"
LF_CXX="$CXX $SANITIZER_FLAGS $DEBUG_FLAGS -fsanitize=fuzzer-no-link"
make -j"$MAYHEM_JOBS" DEBUG=1 CC="$LF_CC" CXX="$LF_CXX" \
  LDLIBS="$LIBS $LSAN_OBJ_LF" TARGET="$SRC/DiscImageCreator-lf"
rm -f "$SRC/DiscImageCreator-lf"
LF_OBJS=$(find . -name '*.o' ! -path ./DiscImageCreator.o | LC_ALL=C sort)
$LF_CXX -O0 -include _compat/winCompat.h -std=c++11 -I. -I_external -I_compat \
  -Dmain=dic_main -c DiscImageCreator.cpp -o "$SRC/mayhem/dic_main.o"
$CC $SANITIZER_FLAGS $DEBUG_FLAGS -c "$STANDALONE_FUZZ_MAIN" -o "$SRC/mayhem/standalone_main.o"
for cmd in sub mds; do
  $LF_CXX -include _compat/winCompat.h -std=c++11 -I. -I_external -I_compat -DDIC_CMD="\"$cmd\"" \
    -c "$SRC/mayhem/cli_file_fuzzer.cc" -o "$SRC/mayhem/${cmd}_harness.o"
  $LF_CXX $LIB_FUZZING_ENGINE -o "$SRC/${cmd}-fuzzer" "$SRC/mayhem/${cmd}_harness.o" \
    "$SRC/mayhem/dic_main.o" $LF_OBJS "$LSAN_OBJ_LF" $LIBS
  $LF_CXX -o "$SRC/${cmd}-fuzzer-standalone" "$SRC/mayhem/standalone_main.o" \
    "$SRC/mayhem/${cmd}_harness.o" "$SRC/mayhem/dic_main.o" $LF_OBJS "$LSAN_OBJ_LF" $LIBS
  rm -f "$SRC/mayhem/${cmd}_harness.o"
done
# The `ifo` target calls AnalyzeIfoFile directly (dic_main.o only supplies the CLI's other symbols).
$LF_CXX -include _compat/winCompat.h -std=c++11 -I. -I_external -I_compat \
  -c "$SRC/mayhem/ifo_fuzzer.cc" -o "$SRC/mayhem/ifo_harness.o"
$LF_CXX $LIB_FUZZING_ENGINE -o "$SRC/ifo-fuzzer" "$SRC/mayhem/ifo_harness.o" "$SRC/mayhem/dic_main.o" \
  $LF_OBJS "$LSAN_OBJ_LF" $LIBS
$LF_CXX -o "$SRC/ifo-fuzzer-standalone" "$SRC/mayhem/standalone_main.o" \
  "$SRC/mayhem/ifo_harness.o" "$SRC/mayhem/dic_main.o" $LF_OBJS "$LSAN_OBJ_LF" $LIBS
rm -f "$SRC/mayhem/ifo_harness.o"
rm -f "$SRC/mayhem/dic_main.o" "$SRC/mayhem/standalone_main.o" "$LSAN_OBJ" "$LSAN_OBJ_LF"

# 2) Oracle build (normal flags, no sanitizers).
make clean-objs >/dev/null
make -j"$MAYHEM_JOBS" DEBUG=1 CC="$CC $COVERAGE_FLAGS" CXX="$CXX $COVERAGE_FLAGS" \
  LDLIBS="$LIBS" TARGET="$SRC/DiscImageCreator-test"
# ... and the same oracle objects with the emulated drive, for the dvd known-answer test.
EMU_OBJ="$SRC/mayhem/emu_drive.o"
$CXX $COVERAGE_FLAGS -O0 -g -c "$SRC/mayhem/emu_drive.cc" -o "$EMU_OBJ"
rm -f "$SRC/DiscImageCreator-emu-test"
make -j"$MAYHEM_JOBS" DEBUG=1 CC="$CC $COVERAGE_FLAGS" CXX="$CXX $COVERAGE_FLAGS" \
  LDFLAGS="-Wl,--wrap=ioctl" LDLIBS="$LIBS $EMU_OBJ" TARGET="$SRC/DiscImageCreator-emu-test"
rm -f "$EMU_OBJ"
make clean-objs >/dev/null
rm -f buildDateTime.h
