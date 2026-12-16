// mayhem/emu_drive.cc — an emulated SCSI DVD-ROM / BD-ROM drive for the `dvd` and `bd` targets.
//
// On Linux every drive command DiscImageCreator sends goes through one call:
// DeviceIoControl (_compat/winCompat.cpp) -> ioctl(fd, SG_IO, sg_io_hdr*). This file is linked
// with -Wl,--wrap=ioctl, so SG_IO requests reach __wrap_ioctl instead of the kernel; every other
// ioctl goes to the real one. No upstream code is replaced: only the device is mocked.
//
// The "disc" is the drive path the CLI was given (the fuzz input file, opened by GetHandle):
// it is a DVD image of 2048-byte user-data sectors that READ(10)/READ(12) serve with pread().
// Everything the program then parses — the ISO9660/UDF volume and directory structures, IFO
// files found through them — comes from that input. The drive identity is fixed: GET
// CONFIGURATION reports a BD-ROM when the CLI command (argv[1], read from /proc/self/cmdline)
// is `bd`, else a DVD-ROM, with a single-layer physical format / disc information. Anything else returns
// CHECK CONDITION / ILLEGAL REQUEST, as a real drive does for an unsupported command.
#include <errno.h>
#include <scsi/sg.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

extern "C" int __real_ioctl(int fd, unsigned long req, ...);

namespace {

const uint32_t kSector = 2048;
// The program reads the whole disc; a small cap keeps each execution short.
const uint32_t kMaxSectors = 4096;
const uint32_t kStartPsn = 0x30000;

// The CLI command (argv[1], from /proc/self/cmdline) picks the medium: 'b' for `bd`
// (BD-ROM), 'c' for `cd` (CD-ROM), else 'd' (DVD-ROM).
char Mode() {
  static char cached = 0;
  if (!cached) {
    char cmd[256] = {};
    int f = open("/proc/self/cmdline", O_RDONLY);
    ssize_t n = f >= 0 ? read(f, cmd, sizeof(cmd) - 1) : -1;
    if (f >= 0) close(f);
    size_t first = n > 0 ? strlen(cmd) + 1 : 0;
    const char* a = (n > 0 && first < (size_t)n) ? cmd + first : "";
    cached = strcmp(a, "bd") == 0 ? 'b' : strcmp(a, "cd") == 0 ? 'c' : 'd';
  }
  return cached;
}
bool IsBd() { return Mode() == 'b'; }
bool IsCd() { return Mode() == 'c'; }

const uint32_t kRawSector = 2352;  // CD: the image holds raw 2352-byte sectors
const uint32_t kMaxCdSectors = 1024;

uint32_t SectorCount(int fd) {
  const uint32_t unit = IsCd() ? kRawSector : kSector;
  const uint32_t cap = IsCd() ? kMaxCdSectors : kMaxSectors;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < (off_t)unit) return 1;
  uint64_t n = (uint64_t)st.st_size / unit;
  return n > cap ? cap : (uint32_t)n;
}

void Be16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
void Be24(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 16); Be16(p + 1, v); }
void Be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); Be24(p + 1, v); }

void Fail(sg_io_hdr_t* h, uint8_t key, uint8_t asc) {
  h->status = 0x02;  // CHECK CONDITION
  h->masked_status = 0x01;  // CHECK CONDITION, shifted
  h->resid = (int)h->dxfer_len;
  if (h->sbp && h->mx_sb_len >= 14) {
    uint8_t* s = h->sbp;
    memset(s, 0, h->mx_sb_len);
    s[0] = 0x70; s[2] = key; s[7] = 10; s[12] = asc;
    h->sb_len_wr = h->mx_sb_len < 18 ? h->mx_sb_len : 18;
  }
}

// Copies `n` bytes of a response into the transfer buffer.
void Give(sg_io_hdr_t* h, const uint8_t* src, uint32_t n) {
  uint32_t len = h->dxfer_len;
  if (!h->dxferp) return;
  memset(h->dxferp, 0, len);
  memcpy(h->dxferp, src, n < len ? n : len);
}

void ReadSectors(int fd, sg_io_hdr_t* h, uint32_t lba, uint32_t count, uint32_t total) {
  if ((uint64_t)lba + count > total) { Fail(h, 0x05, 0x21); return; }  // LBA out of range
  uint8_t* out = (uint8_t*)h->dxferp;
  uint32_t want = count * kSector;
  if (!out || want > h->dxfer_len) want = out ? h->dxfer_len - h->dxfer_len % kSector : 0;
  memset(out, 0, h->dxfer_len);
  if (want && !IsCd()) {
    ssize_t r = pread(fd, out, want, (off_t)lba * kSector);
    (void)r;
  } else if (want) {  // CD: the 2048 user-data bytes of each raw mode-1 sector
    for (uint32_t i = 0; i < want / kSector; i++) {
      ssize_t r = pread(fd, out + i * kSector, kSector, (off_t)(lba + i) * kRawSector + 16);
      (void)r;
    }
  }
}

uint8_t Bcd(uint32_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

// Q subchannel for an LBA of the single data track (ADR 1, track 01, index 01), with its CRC.
void MakeQ(uint8_t* q, int32_t lba) {
  uint32_t a = (uint32_t)(lba + 150);
  uint32_t r = lba < 0 ? (uint32_t)(-lba) : (uint32_t)lba;
  q[0] = 0x41; q[1] = 0x01; q[2] = lba < 0 ? 0x00 : 0x01;
  q[3] = Bcd(r / 4500); q[4] = Bcd(r / 75 % 60); q[5] = Bcd(r % 75); q[6] = 0;
  q[7] = Bcd(a / 4500); q[8] = Bcd(a / 75 % 60); q[9] = Bcd(a % 75);
  uint16_t crc = 0;
  for (int i = 0; i < 10; i++) {
    crc ^= (uint16_t)(q[i] << 8);
    for (int b = 0; b < 8; b++) crc = (uint16_t)(crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1);
  }
  crc = (uint16_t)~crc;
  q[10] = (uint8_t)(crc >> 8); q[11] = (uint8_t)crc;
}

// ECMA-130 Annex B scrambler: a drive reading a data sector as CD-DA returns it scrambled.
void Scramble(uint8_t* p) {
  static uint8_t table[kRawSector];
  static bool ready = false;
  if (!ready) {
    uint16_t lfsr = 1;
    for (uint32_t i = 12; i < kRawSector; i++) {
      uint8_t b = 0;
      for (int bit = 0; bit < 8; bit++) {
        b |= (uint8_t)((lfsr & 1) << bit);
        uint16_t fb = (uint16_t)((lfsr ^ (lfsr >> 1)) & 1);
        lfsr = (uint16_t)((lfsr >> 1) | (fb << 14));
      }
      table[i] = b;
    }
    ready = true;
  }
  for (uint32_t i = 12; i < kRawSector; i++) p[i] ^= table[i];
}

// READ CD (0xBE): raw sectors from the image, optional C2 pointers (all zero) and a generated
// subchannel (raw P-W interleaved, or formatted Q).
void ReadCd(int fd, sg_io_hdr_t* h, int32_t lba, uint32_t count, uint8_t type, uint8_t flags,
            uint8_t sub, uint32_t total) {
  uint8_t* out = (uint8_t*)h->dxferp;
  if (!out) return;
  memset(out, 0, h->dxfer_len);
  if (lba < -150 || (int64_t)lba + count > (int64_t)total + 150) { Fail(h, 0x05, 0x21); return; }
  const uint32_t c2 = (flags & 0x06) == 0x02 ? 294 : (flags & 0x06) == 0x04 ? 296 : 0;
  const uint32_t subLen = sub == 1 || sub == 4 ? 96 : sub == 2 ? 16 : 0;
  const uint32_t unit = kRawSector + c2 + subLen;
  for (uint32_t i = 0; i < count && (i + 1) * unit <= h->dxfer_len; i++) {
    int32_t l = lba + (int32_t)i;
    uint8_t* p = out + i * unit;
    if (l >= 0 && (uint32_t)l < total) {
      ssize_t r = pread(fd, p, kRawSector, (off_t)l * kRawSector);
      (void)r;
      if (type == 1) Scramble(p);  // expected sector type CD-DA
    }
    uint8_t q[12];
    MakeQ(q, l);
    uint8_t* sp = p + kRawSector + c2;
    if (sub == 2) {
      memcpy(sp, q, 12);
    } else if (sub == 1 || sub == 4) {  // raw P-W, 8 channels interleaved per byte
      for (int byte = 0; byte < 96; byte++) {
        int bit = 7 - byte % 8;
        uint8_t v = (uint8_t)(((q[byte / 8] >> bit) & 1) << 6);  // Q is bit 6
        sp[byte] = v;
      }
    }
  }
}

void Handle(int fd, sg_io_hdr_t* h) {
  const uint8_t* c = h->cmdp;
  uint32_t total = SectorCount(fd);
  uint8_t buf[2048 + 64];
  memset(buf, 0, sizeof(buf));
  h->status = 0; h->masked_status = 0; h->host_status = 0; h->driver_status = 0;
  h->resid = 0; h->sb_len_wr = 0;
  switch (c[0]) {
    case 0x00:  // TEST UNIT READY
    case 0x1B:  // START STOP UNIT
    case 0x1E:  // PREVENT ALLOW MEDIUM REMOVAL
    case 0x35:  // SYNCHRONIZE CACHE
      return;
    case 0x12: {  // INQUIRY
      buf[0] = 0x05; buf[1] = 0x80; buf[2] = 0x05; buf[3] = 0x02; buf[4] = 31;
      // A drive listed in upstream's driveOffset.txt (read offset +6), so the CD flow finds its
      // offset there instead of prompting on stdin.
      memcpy(buf + 8, "ASUS    ", 8);
      memcpy(buf + 16, "DRW-24B1ST      ", 16);
      memcpy(buf + 32, "1.00", 4);
      Give(h, buf, 96);
      return;
    }
    case 0x46: {  // GET CONFIGURATION: profile list with DVD-ROM current
      uint8_t* f = buf + 8;
      const uint16_t profile = IsBd() ? 0x0040 : IsCd() ? 0x0008 : 0x0010;  // BD/CD/DVD-ROM
      Be16(f, 0x0000); f[2] = 0x03; f[3] = 4; Be16(f + 4, profile); f[6] = 0x01;
      f += 8;
      Be16(f, 0x0001); f[2] = 0x0B; f[3] = 8; Be32(f + 4, 0x00000002); f[8] = 0x01;  // core
      f += 12;
      Be16(f, 0x0003); f[2] = 0x03; f[3] = 4; f[4] = 0x29;  // removable medium
      f += 8;
      Be16(f, 0x0010); f[2] = 0x01; f[3] = 8; Be32(f + 4, kSector); Be16(f + 8, 16);  // random readable
      f += 12;
      if (IsCd()) {
        Be16(f, 0x001E); f[2] = 0x09; f[3] = 4;  // CD read
        f += 8;
      } else if (IsBd()) {
        Be16(f, 0x0040); f[2] = 0x05; f[3] = 28; f[16] = 0x02;  // BD read: BD-ROM class 0
        f += 32;
      } else {
        Be16(f, 0x001F); f[2] = 0x05; f[3] = 4;  // DVD read
        f += 8;
      }
      uint32_t n = (uint32_t)(f - buf);
      Be32(buf, n - 4);
      Be16(buf + 6, profile);
      Give(h, buf, n);
      return;
    }
    case 0x25:  // READ CAPACITY(10)
      Be32(buf, total - 1); Be32(buf + 4, kSector);
      Give(h, buf, 8);
      return;
    case 0x43: {  // READ TOC/PMA/ATIP
      uint8_t format = c[2] & 0x0F;
      if (format == 0 && (c[9] >> 6)) format = c[9] >> 6;  // old-style format in byte 9
      bool msf = (c[1] & 0x02) != 0;
      auto addr = [&](uint8_t* p, uint32_t lba) {
        if (msf) { uint32_t a = lba + 150; p[1] = (uint8_t)(a / 4500); p[2] = (uint8_t)(a / 75 % 60); p[3] = (uint8_t)(a % 75); }
        else Be32(p, lba);
      };
      if (format == 0) {  // TOC: one data track + lead-out
        Be16(buf, 18); buf[2] = 1; buf[3] = 1;
        buf[5] = 0x14; buf[6] = 1; addr(buf + 8, 0);
        buf[13] = 0x14; buf[14] = 0xAA; addr(buf + 16, total);
        Give(h, buf, 20);
      } else if (format == 1) {  // session info
        Be16(buf, 10); buf[2] = 1; buf[3] = 1; buf[5] = 0x14; buf[6] = 1; addr(buf + 8, 0);
        Give(h, buf, 12);
      } else if (format == 2 && IsCd()) {  // full TOC: A0/A1/A2 + track 1, session 1
        uint8_t* d = buf + 4;
        uint32_t lo = total + 150;
        const uint8_t pts[4][4] = {{0xA0, 1, 0x00, 0}, {0xA1, 1, 0, 0},
                                   {0xA2, (uint8_t)(lo / 4500), (uint8_t)(lo / 75 % 60), (uint8_t)(lo % 75)},
                                   {0x01, 0, 2, 0}};
        for (const auto& pt : pts) {
          d[0] = 1; d[1] = 0x14; d[3] = pt[0];
          d[8] = pt[1]; d[9] = pt[2]; d[10] = pt[3];
          d += 11;
        }
        Be16(buf, (uint32_t)(d - buf) - 2); buf[2] = 1; buf[3] = 1;
        Give(h, buf, (uint32_t)(d - buf));
      } else {
        Fail(h, 0x05, 0x24);
      }
      return;
    }
    case 0x51: {  // READ DISC INFORMATION: complete, finalized disc
      Be16(buf, 32); buf[2] = 0x0E; buf[3] = 1; buf[4] = 1; buf[5] = 1; buf[6] = 1;
      Give(h, buf, 34);
      return;
    }
    case 0x52: {  // READ TRACK INFORMATION
      Be16(buf, 34); buf[2] = 1; buf[3] = 1; buf[5] = 0x04; buf[6] = 0x01;
      Be32(buf + 8, 0); Be32(buf + 24, total);
      Give(h, buf, 36);
      return;
    }
    case 0xAD: {  // READ DVD STRUCTURE / READ DISC STRUCTURE
      uint8_t format = c[7];
      if (c[6] != 0) { Fail(h, 0x05, 0x24); return; }  // single layer
      if ((c[1] & 0x0F) == 1) {  // media type 1: BD
        if (!IsBd()) { Fail(h, 0x05, 0x24); return; }
        if (format == 0x00) {  // disc information: one single-layer BD-ROM DI unit
          Be16(buf, 4096 + 2);
          uint8_t* d = buf + 4;
          d[0] = 'D'; d[1] = 'I'; d[2] = 0x01; d[3] = 0x08; d[5] = 64; d[6] = 1;
          memcpy(d + 8, "BDO", 3); d[11] = 0x11; d[12] = 0x01; d[13] = 0x10;
          Be32(d + 20, 0x00100000); Be32(d + 24, 0x00100000 + total - 1);
          Give(h, buf, 4 + 2048);
        } else if (format == 0xFF) {
          uint8_t* e = buf + 4;
          e[0] = 0x00; e[1] = 0x40; Be16(e + 2, 4096 + 4); e += 4;
          e[0] = 0xFF; e[1] = 0x40; Be16(e + 2, 4); e += 4;
          Be16(buf, (uint32_t)(e - buf) - 2);
          Give(h, buf, (uint32_t)(e - buf));
        } else {
          Fail(h, 0x05, 0x24);
        }
        return;
      }
      if (format == 0x00) {  // physical format information
        Be16(buf, 2048 + 2);
        uint8_t* d = buf + 4;
        d[0] = 0x01;  // DVD-ROM, part version 1
        d[1] = 0x02;  // 120 mm, 10.08 Mbps
        d[2] = 0x01;  // one layer, PTP, embossed
        d[3] = 0x10;  // 0.267 um/bit, 0.74 um/track
        Be24(d + 5, kStartPsn); Be24(d + 9, kStartPsn + total - 1);
        Give(h, buf, 4 + 2048);
      } else if (format == 0x01) {  // copyright: no protection, all regions
        Be16(buf, 6);
        Give(h, buf, 8);
      } else if (format == 0x04) {  // disc manufacturing information
        Be16(buf, 2048 + 2);
        Give(h, buf, 4 + 2048);
      } else if (format == 0xFF) {  // structure list: the three formats above
        const uint16_t list[][2] = {{0x00, 2048 + 4}, {0x01, 8}, {0x04, 2048 + 4}, {0xFF, 4}};
        uint8_t* e = buf + 4;
        for (const auto& l : list) {
          e[0] = (uint8_t)l[0]; e[1] = 0x40; Be16(e + 2, l[1]);
          e += 4;
        }
        Be16(buf, (uint32_t)(e - buf) - 2);
        Give(h, buf, (uint32_t)(e - buf));
      } else {
        Fail(h, 0x05, 0x24);
      }
      return;
    }
    case 0x28:  // READ(10)
      ReadSectors(fd, h, (uint32_t)c[2] << 24 | c[3] << 16 | c[4] << 8 | c[5],
                  (uint32_t)c[7] << 8 | c[8], total);
      return;
    case 0xA8:  // READ(12)
      ReadSectors(fd, h, (uint32_t)c[2] << 24 | c[3] << 16 | c[4] << 8 | c[5],
                  (uint32_t)c[6] << 24 | c[7] << 16 | c[8] << 8 | c[9], total);
      return;
    case 0xBE:  // READ CD
      if (!IsCd()) { Fail(h, 0x05, 0x20); return; }
      ReadCd(fd, h, (int32_t)((uint32_t)c[2] << 24 | c[3] << 16 | c[4] << 8 | c[5]),
             (uint32_t)c[6] << 16 | c[7] << 8 | c[8], (uint8_t)((c[1] >> 2) & 0x07), c[9],
             c[10] & 0x07, total);
      return;
    default:
      Fail(h, 0x05, 0x20);  // INVALID COMMAND OPERATION CODE
      return;
  }
}

}  // namespace

extern "C" int __wrap_ioctl(int fd, unsigned long req, ...) {
  va_list ap;
  va_start(ap, req);
  void* arg = va_arg(ap, void*);
  va_end(ap);
  if (req == SG_IO && arg) {
    sg_io_hdr_t* h = (sg_io_hdr_t*)arg;
    if (!h->cmdp || h->cmd_len < 6) { errno = EINVAL; return -1; }
    Handle(fd, h);
    return 0;
  }
  return __real_ioctl(fd, req, arg);
}
