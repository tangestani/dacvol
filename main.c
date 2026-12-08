/* dacvol - set the hardware volume of a USB Audio Class DAC on PS5.
 *
 * Talks to the DAC's audio Feature Unit via libSceUsbd (libusb-like) control
 * transfers. Default target: iFi GO link Max (2fc6:f082), 0 dB.
 *
 * usage: dacvol [-v] [-1|-r] [-d <dB>] [-o <dB>] [-i vid:pid]
 *   (no mode)  daemon: stay resident; whenever the console writes the DAC's
 *              master volume, rewrite it as value+<offset> clamped to <ceiling>
 *              (defaults: offset 100 => always pin to ceiling 0 dB) and toggle
 *              mute so the DAC latches it. Logs to /data/dacvol/dacvol.log.
 *   -k         stop a running daemon (then exit, or continue if no mode given)
 *   -1         one-shot: set master volume to <ceiling> dB and exit
 *   -r         read-only: print current levels and exit
 *   -v         verbose (list all USB devices, dump descriptors)
 *   -d <dB>    ceiling in dB (<= 0, default 0 = max)
 *   -o <dB>    offset added to the console's value in daemon mode (default 28.14)
 *   -i vid:pid extra device id to target (hex); defaults: 2fc6:f082, 0000:6011
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <time.h>
#include <sys/file.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/syscall.h>
#include <sys/user.h>

#ifndef DACVOL_VERSION
#define DACVOL_VERSION "dev"
#endif

typedef struct libusb_device libusb_device;
typedef struct libusb_device_handle libusb_device_handle;

struct __attribute__((packed)) dev_desc {
  uint8_t bLength, bDescriptorType; uint16_t bcdUSB;
  uint8_t bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize0;
  uint16_t idVendor, idProduct, bcdDevice;
  uint8_t iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
};

static int  (*p_init)(void);
static int  (*p_exit)(void);
static int  (*p_get_list)(libusb_device***);
static void (*p_free_list)(libusb_device**, int);
static int  (*p_get_dev_desc)(libusb_device*, struct dev_desc*);
static int  (*p_open)(libusb_device*, libusb_device_handle**);
static void (*p_close)(libusb_device_handle*);
static int  (*p_ctrl)(libusb_device_handle*, uint8_t, uint8_t, uint16_t, uint16_t, uint8_t*, uint16_t, uint32_t);
static uint8_t (*p_bus)(libusb_device*);
static uint8_t (*p_addr)(libusb_device*);
static int (*p_notify)(int, void*, size_t, int);

static int verbose = 0;
static uint16_t ids[8][2] = { {0x2fc6, 0xf082}, {0x0000, 0x6011} };
static int nids = 2;
static int wanted(uint16_t v, uint16_t p) { for(int i = 0; i < nids; i++) if(ids[i][0] == v && ids[i][1] == p) return 1; return 0; }
struct fu_info { int ac_if; int uac2; int fu_id; int nch; uint8_t bma[8][4]; int ctl_size; };
static int read_only = 0;
static int only_ch = -1;
static int mute_set = -1;
static int toggle_after = 0;
/* kill every other process whose command name contains "dacvol" */
static int kill_others(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0}; size_t sz = 0; int killed = 0;
  if(sysctl(mib, 4, NULL, &sz, NULL, 0)) return -1;
  char* buf = malloc(sz); if(!buf) return -1;
  if(sysctl(mib, 4, buf, &sz, NULL, 0)) { free(buf); return -1; }
  for(char* p = buf; p < buf + sz;) {
    struct kinfo_proc* ki = (struct kinfo_proc*)p; if(ki->ki_structsize <= 0) break; p += ki->ki_structsize;
    if(ki->ki_pid != getpid() && strstr(ki->ki_comm, "dacvol")) { int r = kill(ki->ki_pid, SIGTERM); printf("dacvol: killed pid %d (%s) r=%d\n", ki->ki_pid, ki->ki_comm, r); if(!r) killed++; }
  }
  free(buf); return killed;
}
static void mute_toggle(libusb_device_handle* h, struct fu_info* fi) {
  uint8_t m = 1; p_ctrl(h, 0x21, 0x01, (0x01 << 8) | 0, (fi->fu_id << 8) | fi->ac_if, &m, 1, 1000);
  usleep(30 * 1000);
  m = 0; int r = p_ctrl(h, 0x21, 0x01, (0x01 << 8) | 0, (fi->fu_id << 8) | fi->ac_if, &m, 1, 1000);
  printf("  mute toggled to latch volume (r=%d)\n", r);
}
static void logts(void) { time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); printf("%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec); }

#define TIMEOUT 1000
/* UAC1 */
#define UAC1_SET_CUR 0x01
#define UAC1_GET_CUR 0x81
#define UAC1_GET_MIN 0x82
#define UAC1_GET_MAX 0x83
#define UAC1_GET_RES 0x84
/* UAC2 */
#define UAC2_CUR   0x01
#define UAC2_RANGE 0x02
#define CS_MUTE   0x01
#define CS_VOLUME 0x02

static void toast(const char* msg) {
  if(!p_notify) return;
  struct { char pad[0x2d]; char message[0xc30-0x2d]; } req;
  memset(&req, 0, sizeof req);
  /* known layout: type@0x00=0, use_icon_image_uri@0x10=1? keep zeroed, message@0x2d */
  strncpy(req.message, msg, sizeof(req.message)-1);
  p_notify(0, &req, sizeof req, 0);
}

static int load_usbd(void) {
  void* h = dlopen("libSceUsbd.sprx", RTLD_LAZY);
  if(!h) { printf("dlopen libSceUsbd.sprx failed: %s\n", dlerror()); return -1; }
#define SYM(var, name) do { if(!(var = dlsym(h, name))) { printf("dlsym %s failed: %s\n", name, dlerror()); return -1; } } while(0)
  SYM(p_init, "sceUsbdInit");
  SYM(p_exit, "sceUsbdExit");
  SYM(p_get_list, "sceUsbdGetDeviceList");
  SYM(p_free_list, "sceUsbdFreeDeviceList");
  SYM(p_get_dev_desc, "sceUsbdGetDeviceDescriptor");
  SYM(p_open, "sceUsbdOpen");
  SYM(p_close, "sceUsbdClose");
  SYM(p_ctrl, "sceUsbdControlTransfer");
  SYM(p_bus, "sceUsbdGetBusNumber");
  SYM(p_addr, "sceUsbdGetDeviceAddress");
#undef SYM
  p_notify = dlsym(RTLD_DEFAULT, "sceKernelSendNotificationRequest");
  return 0;
}


static int get_config(libusb_device_handle* h, uint8_t* buf, int cap) {
  int r = p_ctrl(h, 0x80, 6, 0x0200, 0, buf, 9, TIMEOUT);
  if(r < 9) { printf("GET_DESCRIPTOR(config,9) failed: %d\n", r); return -1; }
  int total = buf[2] | (buf[3] << 8);
  if(total > cap) total = cap;
  r = p_ctrl(h, 0x80, 6, 0x0200, 0, buf, total, TIMEOUT);
  if(r < total) { printf("GET_DESCRIPTOR(config,%d) returned %d\n", total, r); if(r < 9) return -1; total = r; }
  return total;
}

static int parse_fu(uint8_t* cfg, int len, struct fu_info* fi) {
  int i = 0, cur_if = -1, cur_class = 0, cur_sub = 0, cur_proto = 0;
  memset(fi, 0, sizeof *fi); fi->ac_if = -1; fi->fu_id = -1;
  while(i + 2 <= len) {
    int l = cfg[i], t = cfg[i+1];
    if(l < 2 || i + l > len) break;
    uint8_t* d = cfg + i;
    if(t == 4) { cur_if = d[2]; cur_class = d[5]; cur_sub = d[6]; cur_proto = d[7];
      if(verbose) printf("  if %d alt %d class %02x/%02x proto %02x\n", d[2], d[3], d[5], d[6], d[7]);
      if(cur_class == 1 && cur_sub == 1 && fi->ac_if < 0) { fi->ac_if = cur_if; fi->uac2 = (cur_proto == 0x20); }
    } else if(t == 0x24 && cur_class == 1 && cur_sub == 1 && d[2] == 6 && fi->fu_id < 0) {
      fi->fu_id = d[3];
      if(fi->uac2) { fi->nch = (l - 6) / 4 - 1; fi->ctl_size = 4;
        for(int c = 0; c <= fi->nch && c < 8; c++) memcpy(fi->bma[c], d + 5 + 4*c, 4);
      } else { fi->ctl_size = d[5]; fi->nch = fi->ctl_size ? (l - 7) / fi->ctl_size - 1 : 0;
        for(int c = 0; c <= fi->nch && c < 8; c++) memcpy(fi->bma[c], d + 6 + fi->ctl_size*c, fi->ctl_size);
      }
      if(verbose) { printf("  feature unit id %d, %d ch, controls:", fi->fu_id, fi->nch); for(int c = 0; c <= fi->nch && c < 8; c++) printf(" %02x%02x%02x%02x", fi->bma[c][3], fi->bma[c][2], fi->bma[c][1], fi->bma[c][0]); printf("\n"); }
    }
    i += l;
  }
  return (fi->ac_if >= 0 && fi->fu_id >= 0) ? 0 : -1;
}

static int has_volume(struct fu_info* fi, int ch) {
  if(ch > fi->nch) return 0;
  if(fi->uac2) return (fi->bma[ch][0] & 0x0c) != 0;   /* bits 2-3: volume */
  return (fi->bma[ch][0] & 0x02) != 0;                 /* bit 1: volume */
}

static int get16(libusb_device_handle* h, struct fu_info* fi, uint8_t req, int cs, int ch, int16_t* out) {
  uint8_t b[2] = {0,0};
  int r = p_ctrl(h, 0xA1, req, (cs << 8) | ch, (fi->fu_id << 8) | fi->ac_if, b, 2, TIMEOUT);
  if(r < 0) return r;
  *out = (int16_t)(b[0] | (b[1] << 8));
  return r;
}

static int set16(libusb_device_handle* h, struct fu_info* fi, int cs, int ch, int16_t v) {
  uint8_t b[2] = { v & 0xff, (v >> 8) & 0xff };
  return p_ctrl(h, 0x21, UAC1_SET_CUR /* same code as UAC2 CUR */, (cs << 8) | ch, (fi->fu_id << 8) | fi->ac_if, b, 2, TIMEOUT);
}

static void print_db(const char* label, int16_t v) { printf("%s%+.2f dB (0x%04x)", label, v / 256.0, (uint16_t)v); }

static int apply(libusb_device_handle* h, double target_db) {
  uint8_t cfg[1024];
  struct fu_info fi;
  int len = get_config(h, cfg, sizeof cfg);
  if(len < 0) return -1;
  if(verbose) { printf("config descriptor (%d bytes):\n", len); for(int i = 0; i < len; i++) printf("%02x%s", cfg[i], (i % 32 == 31) ? "\n" : " "); printf("\n"); }
  if(parse_fu(cfg, len, &fi)) { printf("no audio control feature unit found in config descriptor\n"); return -1; }
  printf("audio mode: %s, control interface %d, feature unit %d, %d channels\n", fi.uac2 ? "UAC2" : "UAC1", fi.ac_if, fi.fu_id, fi.nch);
  if(mute_set >= 0) {
    uint8_t m = mute_set ? 1 : 0, rb = 0xff;
    int r = p_ctrl(h, 0x21, UAC1_SET_CUR, (CS_MUTE << 8) | 0, (fi.fu_id << 8) | fi.ac_if, &m, 1, TIMEOUT);
    p_ctrl(h, 0xA1, fi.uac2 ? UAC2_CUR : UAC1_GET_CUR, (CS_MUTE << 8) | 0, (fi.fu_id << 8) | fi.ac_if, &rb, 1, TIMEOUT);
    printf("  master mute set %d -> r=%d, readback %d\n", m, r, rb);
    return (r >= 0 && rb == m) ? 0 : -1;
  }

  int16_t target = (int16_t)(target_db * 256.0);
  int ok = 0;
  for(int ch = 0; ch <= fi.nch && ch < 8; ch++) {
    if(!has_volume(&fi, ch)) continue;
    if(only_ch >= 0 && ch != only_ch) continue;
    int16_t cur = 0, mn = 0, mx = 0, res = 0; int r;
    if(fi.uac2) {
      uint8_t rb[32]; memset(rb, 0, sizeof rb);
      r = p_ctrl(h, 0xA1, UAC2_RANGE, (CS_VOLUME << 8) | ch, (fi.fu_id << 8) | fi.ac_if, rb, sizeof rb, TIMEOUT);
      if(r >= 8) { mn = rb[2] | rb[3] << 8; mx = rb[4] | rb[5] << 8; res = rb[6] | rb[7] << 8; }
      else { printf("  ch%d: RANGE failed (%d)\n", ch, r); }
      r = get16(h, &fi, UAC2_CUR, CS_VOLUME, ch, &cur);
    } else {
      get16(h, &fi, UAC1_GET_MIN, CS_VOLUME, ch, &mn);
      get16(h, &fi, UAC1_GET_MAX, CS_VOLUME, ch, &mx);
      get16(h, &fi, UAC1_GET_RES, CS_VOLUME, ch, &res);
      r = get16(h, &fi, UAC1_GET_CUR, CS_VOLUME, ch, &cur);
    }
    if(r < 0) { printf("  ch%d: GET_CUR failed (%d)\n", ch, r); continue; }
    printf("  ch%d: ", ch); print_db("range ", mn); print_db(" .. ", mx); print_db(", step ", res); print_db(", current ", cur); printf("\n");
    int16_t t = target; if(mx != 0 || mn != 0) { if(t > mx) t = mx; if(t < mn) t = mn; }
    if(read_only) { ok++; continue; }
    if(cur == t) { printf("  ch%d: already at target\n", ch); ok++; continue; }
    r = set16(h, &fi, CS_VOLUME, ch, t);
    if(r < 0) { printf("  ch%d: SET_CUR failed (%d)\n", ch, r); continue; }
    int16_t after = cur;
    get16(h, &fi, fi.uac2 ? UAC2_CUR : UAC1_GET_CUR, CS_VOLUME, ch, &after);
    printf("  ch%d: set ", ch); print_db("", t); print_db(" -> readback ", after); printf("\n");
    if(after == t) ok++;
  }
  if(toggle_after && !read_only) mute_toggle(h, &fi);
  /* make sure master mute is off (UAC1 bit0 / UAC2 bits0-1) */
  if(fi.nch >= 0 && ((fi.uac2 && (fi.bma[0][0] & 0x03)) || (!fi.uac2 && (fi.bma[0][0] & 0x01)))) {
    uint8_t m = 1;
    int r = p_ctrl(h, 0xA1, fi.uac2 ? UAC2_CUR : UAC1_GET_CUR, (CS_MUTE << 8) | 0, (fi.fu_id << 8) | fi.ac_if, &m, 1, TIMEOUT);
    if(r >= 1) { printf("  master mute: %d\n", m); if(m && !read_only) { m = 0; r = p_ctrl(h, 0x21, UAC1_SET_CUR, (CS_MUTE << 8) | 0, (fi.fu_id << 8) | fi.ac_if, &m, 1, TIMEOUT); printf("  unmute -> %d\n", r); } }
  }
  return ok ? 0 : -1;
}

/* returns 1 if device found (and *key set), 0 if absent, <0 on error */
static int find_and_apply(double target_db, int do_apply, int* key, int* applied_ok) {
  libusb_device** list = NULL;
  int n = p_get_list(&list);
  if(n < 0 || !list) { printf("sceUsbdGetDeviceList failed: %d\n", n); return -1; }
  int found = 0;
  for(int i = 0; i < n; i++) {
    struct dev_desc dd; memset(&dd, 0, sizeof dd);
    int r = p_get_dev_desc(list[i], &dd);
    uint8_t bus = p_bus(list[i]), addr = p_addr(list[i]);
    if(verbose) printf("usb %d.%d: %04x:%04x (class %02x, r=%d)\n", bus, addr, dd.idVendor, dd.idProduct, dd.bDeviceClass, r);
    if(r < 0 || !wanted(dd.idVendor, dd.idProduct)) continue;
    found = 1;
    int k = (bus << 8) | addr;
    if(key) *key = k;
    if(!do_apply) continue;
    libusb_device_handle* h = NULL;
    r = p_open(list[i], &h);
    if(r < 0 || !h) { printf("sceUsbdOpen %04x:%04x failed: %d (0x%x)\n", dd.idVendor, dd.idProduct, r, r); continue; }
    if(read_only) printf("(read-only)\n");
    printf("opened %04x:%04x at usb %d.%d (bcdDevice %x.%02x)\n", dd.idVendor, dd.idProduct, bus, addr, dd.bcdDevice >> 8, dd.bcdDevice & 0xff);
    r = apply(h, target_db);
    if(applied_ok) *applied_ok = (r == 0);
    p_close(h);
  }
  p_free_list(list, 1);
  return found;
}


/* daemon: open the DAC once it appears, poll master volume, and whenever the
 * value changes underneath us (console wrote it), re-write it with +offset. */
static void daemon_loop(double ceiling_db, double offset_db) {
  int16_t ceiling = (int16_t)(ceiling_db * 256.0);
  int16_t offset = (int16_t)(offset_db * 256.0);
  libusb_device_handle* h = NULL; struct fu_info fi; int16_t last_written = 0x7fff; int have = 0;
  for(;;) {
    if(!have) {
      libusb_device** list = NULL; int n = p_get_list(&list);
      if(n > 0 && list) {
        for(int i = 0; i < n && !have; i++) {
          struct dev_desc dd; memset(&dd, 0, sizeof dd);
          if(p_get_dev_desc(list[i], &dd) < 0 || !wanted(dd.idVendor, dd.idProduct)) continue;
          sleep(2); /* let the console's audio driver finish its own setup */
          if(p_open(list[i], &h) < 0 || !h) { h = NULL; continue; }
          uint8_t cfg[1024]; int len = get_config(h, cfg, sizeof cfg);
          if(len < 0 || parse_fu(cfg, len, &fi)) { p_close(h); h = NULL; continue; }
          have = 1; last_written = 0x7fff;
          logts(); printf("DAC %04x:%04x at usb %d.%d: %s, fu %d\n", dd.idVendor, dd.idProduct, p_bus(list[i]), p_addr(list[i]), fi.uac2 ? "UAC2" : "UAC1", fi.fu_id);
        }
        p_free_list(list, 1);
      }
      if(!have) { sleep(1); continue; }
    }
    int16_t cur = 0;
    int r = get16(h, &fi, fi.uac2 ? UAC2_CUR : UAC1_GET_CUR, CS_VOLUME, 0, &cur);
    if(r < 0) { logts(); printf("GET_CUR failed (%d), DAC gone? rescanning\n", r); p_close(h); h = NULL; have = 0; sleep(1); continue; }
    if(cur != last_written) {
      int32_t v = (int32_t)cur + offset; if(v > ceiling) v = ceiling; if(v < -0x3f80) v = -0x3f80;
      v &= ~0x7f; /* 0.5 dB steps */
      int16_t t = (int16_t)v;
      r = set16(h, &fi, CS_VOLUME, 0, t);
      if(last_written == 0x7fff) for(int c = 1; c <= fi.nch && c < 8; c++) if(has_volume(&fi, c)) set16(h, &fi, CS_VOLUME, c, ceiling);
      mute_toggle(h, &fi);
      int16_t after = cur; get16(h, &fi, fi.uac2 ? UAC2_CUR : UAC1_GET_CUR, CS_VOLUME, 0, &after);
      logts(); printf("console set master %+.2f dB -> wrote %+.2f dB (readback %+.2f, r=%d)\n", cur / 256.0, t / 256.0, after / 256.0, r);
      last_written = after;
      if(r >= 0 && after == t) { char m[96]; snprintf(m, sizeof m, "DAC volume %+.1f dB", t / 256.0); toast(m); }
    }
    usleep(400 * 1000);
  }
}

int main(int argc, char** argv) {
  /* elfldr names every payload process "payload.elf"; rename it like ftpsrv/shadowmountplus do */
  syscall(SYS_thr_set_name, -1, "dacvol.elf");
  double ceiling_db = 0.0, offset_db = 100.0; int kill_old = 0; int mode = 0; /* 0 daemon, 1 one-shot, 2 read-only */
  for(int i = 1; i < argc; i++) {
    if(!strcmp(argv[i], "-v")) verbose = 1;
    else if(!strcmp(argv[i], "-1")) mode = 1;
    else if(!strcmp(argv[i], "-r")) { mode = 2; read_only = 1; }
    else if(!strcmp(argv[i], "-d") && i + 1 < argc) ceiling_db = atof(argv[++i]);
    else if(!strcmp(argv[i], "-o") && i + 1 < argc) offset_db = atof(argv[++i]);
    else if(!strcmp(argv[i], "-c") && i + 1 < argc) only_ch = atoi(argv[++i]);
    else if(!strcmp(argv[i], "-m") && i + 1 < argc) { mute_set = atoi(argv[++i]); mode = 1; }
    else if(!strcmp(argv[i], "-t")) toggle_after = 1;
    else if(!strcmp(argv[i], "-k")) kill_old = 1;
    else if(!strcmp(argv[i], "-i") && i + 1 < argc) { unsigned v, p; if(sscanf(argv[++i], "%x:%x", &v, &p) == 2 && nids < 8) { ids[nids][0] = v; ids[nids][1] = p; nids++; } }
    else { printf("usage: dacvol [-v] [-1|-r] [-d dB] [-o dB] [-i vid:pid]\n"); return 1; }
  }
  if(ceiling_db > 0) ceiling_db = 0;
  signal(SIGPIPE, SIG_IGN);
  setvbuf(stdout, NULL, _IONBF, 0);
  if(load_usbd()) return 1;
  int r = p_init();
  if(r < 0) { printf("sceUsbdInit failed: %d (0x%x)\n", r, r); return 1; }

  if(kill_old && mode == 0 && argc == 2) { /* plain "-k": stop daemon only */
    int k = kill_others(); printf("dacvol: stopped %d instance(s)\n", k); p_exit(); return k > 0 ? 0 : 1;
  }
  if(mode) {
    printf("dacvol: %s, ceiling %+.1f dB\n", mode == 2 ? "read-only" : "one-shot", ceiling_db);
    int ok = 0;
    r = find_and_apply(ceiling_db, 1, NULL, &ok);
    if(r == 0) printf("DAC not found on USB\n");
    else if(r > 0) { printf(ok ? "done\n" : "finished with errors\n"); if(ok && mode == 1) toast("DAC volume set"); }
    p_exit();
    return (r > 0 && ok) ? 0 : 1;
  }

  /* daemon mode: single instance, log to file, detach from the loader socket */
  if(kill_old) { int k = kill_others(); printf("dacvol: stopped %d old instance(s)\n", k); if(k > 0) sleep(1); }
  int lfd = open("/data/dacvol/lock", O_RDWR | O_CREAT, 0666);
  if(lfd >= 0 && flock(lfd, LOCK_EX | LOCK_NB) < 0) { printf("dacvol: already running\n"); return 0; }
  if(lfd >= 0) { char pb[32]; int n = snprintf(pb, sizeof pb, "%d\n", getpid()); ftruncate(lfd, 0); pwrite(lfd, pb, n, 0); }
  printf("dacvol " DACVOL_VERSION ": daemon started, offset %+.2f dB, ceiling %+.1f dB, log /data/dacvol/dacvol.log\n", offset_db, ceiling_db);
  int log = open("/data/dacvol/dacvol.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
  if(log >= 0) { dup2(log, 1); dup2(log, 2); close(log); }
  logts(); printf("daemon start (v" DACVOL_VERSION "): offset %+.2f dB, ceiling %+.1f dB\n", offset_db, ceiling_db);
  daemon_loop(ceiling_db, offset_db);
  return 0;
}
