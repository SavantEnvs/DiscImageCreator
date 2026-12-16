// mayhem/ifo_fuzzer.cc: libFuzzer harness for AnalyzeIfoFile (DiscImageCreator/check.cpp), the
// parser of a DVD-Video disc's IFO files. The CLI's `dvd` command calls it on the mounted disc:
// it reads <drive>/VIDEO_TS/VIDEO_TS.IFO and then <drive>/VIDEO_TS/VTS_nn_0.IFO with fopen.
//
// Each input is `[u16 little-endian N][N bytes: VIDEO_TS.IFO][rest: the VTS_nn_0.IFO]`. It is
// unpacked into a private $TMPDIR scratch "disc" (<scratch>/VIDEO_TS/{VIDEO_TS.IFO,VTS_01_0.IFO,
// VTS_02_0.IFO}; the rest is written to both VTS files, so a disc with several title sets is
// reached) and AnalyzeIfoFile(pDevice, pDisc) is called with pDevice->drivepath = <scratch> and a
// zeroed DISC, as `dvd` calls it. No emulated drive is involved. The disc log (g_LogFile.fpDisc,
// where AnalyzeIfoFile prints what it parsed, and whose arguments the code only reads when the log
// is open) points at a file in the scratch dir.
//
// State kept across inputs: the scratch dir, the open log file (truncated per input) and the
// zeroed DEVICE/DISC (AnalyzeIfoFile only sets DISC.DVD.discType, rewritten on every call).
// Inputs shorter than the 2-byte length prefix are rejected (-1): that prefix is this harness's
// own framing, not part of the IFO format. Nothing else is filtered.
#include "struct.h"
#include "check.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

extern LOG_FILE g_LogFile;

static std::string g_dir;
static PDEVICE g_dev;
static PDISC g_disc;

static void write_file(const std::string& path, const uint8_t* d, size_t n) {
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) { perror("fopen"); abort(); }
  if (n && fwrite(d, 1, n, f) != n) { perror("fwrite"); abort(); }
  fclose(f);
}

extern "C" int LLVMFuzzerInitialize(int*, char***) {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = "/tmp";
  std::string tmpl = std::string(tmp) + "/dic-ifo-XXXXXX";
  char* dir = mkdtemp(&tmpl[0]);
  if (!dir) { perror("mkdtemp"); abort(); }
  g_dir = dir;
  if (mkdir((g_dir + "/VIDEO_TS").c_str(), 0700) != 0) { perror("mkdir"); abort(); }
  g_dev = (PDEVICE)calloc(1, sizeof(DEVICE));
  g_disc = (PDISC)calloc(1, sizeof(DISC));
  if (!g_dev || !g_disc || g_dir.size() >= sizeof(g_dev->drivepath)) abort();
  memcpy(g_dev->drivepath, g_dir.c_str(), g_dir.size());
  g_LogFile.fpDisc = fopen((g_dir + "/disc.log").c_str(), "w+");
  if (!g_LogFile.fpDisc) { perror("fopen log"); abort(); }
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 2) return -1;
  size_t n = data[0] | (data[1] << 8);
  data += 2; size -= 2;
  if (n > size) n = size;
  write_file(g_dir + "/VIDEO_TS/VIDEO_TS.IFO", data, n);
  write_file(g_dir + "/VIDEO_TS/VTS_01_0.IFO", data + n, size - n);
  write_file(g_dir + "/VIDEO_TS/VTS_02_0.IFO", data + n, size - n);
  rewind(g_LogFile.fpDisc);
  if (ftruncate(fileno(g_LogFile.fpDisc), 0) != 0) abort();
  AnalyzeIfoFile(g_dev, g_disc);
  return 0;
}
