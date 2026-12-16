// mayhem/cli_file_fuzzer.cc: libFuzzer harness for the two file commands of the real CLI,
// `DiscImageCreator sub <file.sub>` and `DiscImageCreator mds <file.mds>`.
//
// The CLI picks its parser from the command word and the file's extension, and writes its
// *_subReadable.txt / *_mdsReadable.txt report beside the input. A file-input (AFL) target got
// inputs staged under names without that extension, so it never reached the parser. This harness
// writes each input to <scratch>/fuzz.<ext> in a private $TMPDIR scratch directory and calls the
// CLI's own main() (DiscImageCreator.cpp, compiled with -Dmain=dic_main) with
// {"DiscImageCreator", "<cmd>", "<scratch>/fuzz.<ext>"}, exactly as a user would run it.
//
// State kept across inputs: only the scratch directory. The input file and the reports are
// rewritten (truncating fopen) on every call. main() re-initialises its own path buffers and
// closes every log file it opens before returning.
//
// Rejected inputs (return -1): for `mds`, files shorter than the format's fixed file header
// (MDS_HEADER, struct.h). An Alcohol .mds file always begins with that fixed-size header
// ("MEDIA DESCRIPTOR" id, media type, session count, block offsets), and WriteParsingMdsfile
// copies it unconditionally (output.cpp, `memcpy(&h, data, sizeof(MDS_HEADER))`). Every shorter
// input overreads there; that one bug is reported, and the filter lets fuzzing reach the session,
// track and DVD-block parsing behind it. Nothing else is filtered.
//
// Build with -DDIC_CMD='"sub"' or -DDIC_CMD='"mds"', with the project's include flags
// (-include _compat/winCompat.h -I. -I_external -I_compat) for struct.h.
#include "struct.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

#ifndef DIC_CMD
#error "define DIC_CMD as \"sub\" or \"mds\""
#endif

int dic_main(int argc, char* argv[]);

static std::string g_input;

extern "C" int LLVMFuzzerInitialize(int*, char***) {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = "/tmp";
  std::string tmpl = std::string(tmp) + "/dic-" DIC_CMD "-XXXXXX";
  char* dir = mkdtemp(&tmpl[0]);
  if (!dir) { perror("mkdtemp"); abort(); }
  g_input = std::string(dir) + "/fuzz." DIC_CMD;
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (strcmp(DIC_CMD, "mds") == 0 && size < sizeof(MDS_HEADER)) return -1;
  FILE* f = fopen(g_input.c_str(), "wb");
  if (!f) { perror("fopen"); abort(); }
  if (size && fwrite(data, 1, size, f) != size) { perror("fwrite"); abort(); }
  fclose(f);
  char a0[] = "DiscImageCreator";
  char a1[] = DIC_CMD;
  std::string path = g_input;
  char* argv[] = {a0, a1, &path[0], nullptr};
  dic_main(3, argv);
  return 0;
}
