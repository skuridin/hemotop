// bridge_core.c - Shared helpers, static hardware info, clock, and lifecycle.
//
// Strictly read-only. The bridge is single-threaded: caches are unsynchronized
// and touched only on the TUI main thread between hemotop_init() and
// hemotop_shutdown(); shutdown is idempotent.

#include "bridge_internal.h"

#include <errno.h>
#include <mach/mach.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

// ===========================================================================
// Small helpers
// ===========================================================================

void hb_cf_to_cstr(CFStringRef s, char *buf, size_t n) {
  if (buf == NULL || n == 0) return;
  buf[0] = '\0';
  if (s != NULL) CFStringGetCString(s, buf, (CFIndex)n, kCFStringEncodingUTF8);
}

mach_timebase_info_data_t hb_tb;

int hb_ensure_timebase(void) {
  if (hb_tb.denom == 0) mach_timebase_info(&hb_tb);
  return hb_tb.denom != 0;
}

uint64_t hb_monotonic_ns(void) {
  if (!hb_ensure_timebase()) return 0;
  return (uint64_t)((__uint128_t)mach_absolute_time() * hb_tb.numer / hb_tb.denom);
}

int hb_cfnumber_to_ll(CFTypeRef ref, long long *out) {
  if (ref == NULL || CFGetTypeID(ref) != CFNumberGetTypeID()) return 0;
  return CFNumberGetValue((CFNumberRef)ref, kCFNumberLongLongType, out) ? 1 : 0;
}

// Bounded NUL-terminated copy: copies at most min(src_limit, dst_size - 1)
// bytes from `src` (stopping at its NUL) and returns the copied length.
size_t hb_copy_bounded(char *dst, size_t dst_size, const char *src,
                           size_t src_limit) {
  if (dst == NULL || dst_size == 0) return 0;
  size_t max = src_limit < dst_size - 1 ? src_limit : dst_size - 1;
  size_t n = (src != NULL) ? strnlen(src, max) : 0;
  if (n > 0) memcpy(dst, src, n);
  dst[n] = '\0';
  return n;
}

void hb_sysctl_buf_free(hemotop_sysctl_buf_t *sb) {
  free(sb->buf);
  sb->buf = NULL;
  sb->cap = 0;
}

// Reads `mib` into `sb`, growing it on demand (initial `min_cap`, ENOMEM retry
// up to `max_cap`, sizing the retry from the kernel hint + `slop`). Returns 0
// and sets `*out_len` on success, -1 on failure.
int hb_sysctl_fetch(int *mib, unsigned mib_len, hemotop_sysctl_buf_t *sb,
                        size_t min_cap, size_t max_cap, size_t slop,
                        size_t *out_len) {
  if (sb->cap < min_cap) {
    char *nb = (char *)realloc(sb->buf, min_cap);
    if (nb == NULL) return -1;
    sb->buf = nb;
    sb->cap = min_cap;
  }
  size_t len = sb->cap;
  if (sysctl(mib, mib_len, sb->buf, &len, NULL, 0) < 0) {
    if (errno != ENOMEM) return -1;
    size_t want = len + len / 4 + slop;
    size_t ncap = sb->cap * 2;
    if (want > ncap) ncap = want;
    if (ncap > max_cap) return -1;
    char *nb = (char *)realloc(sb->buf, ncap);
    if (nb == NULL) return -1;
    sb->buf = nb;
    sb->cap = ncap;
    len = sb->cap;
    if (sysctl(mib, mib_len, sb->buf, &len, NULL, 0) < 0) return -1;
  }
  if (len == 0) return -1;
  *out_len = len;
  return 0;
}

// Cached Mach host port: mach_host_self() adds a send right on every call, so
// it is acquired once and deallocated in hemotop_shutdown().
static mach_port_t g_host_port = MACH_PORT_NULL;

mach_port_t hb_host_port(void) {
  if (g_host_port == MACH_PORT_NULL) g_host_port = mach_host_self();
  return g_host_port;
}

// ===========================================================================
// Static hardware / session info
// ===========================================================================

hemotop_hw_info_t hb_hw = {.page_size = 16384};

static int sysctl_int(const char *name, int *out) {
  int v = 0;
  size_t sz = sizeof(v);
  if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return 0;
  *out = v;
  return 1;
}

static int sysctl_u64(const char *name, uint64_t *out) {
  uint64_t v = 0;
  size_t sz = sizeof(v);
  if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return 0;
  *out = v;
  return 1;
}

static int get_gpu_core_count(void) {
  CFMutableDictionaryRef match = IOServiceMatching("AGXAccelerator");
  if (match == NULL) return 0;
  io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
  if (svc == 0) return 0;
  int count = 0;
  CFTypeRef ref = IORegistryEntrySearchCFProperty(
      svc, kIOServicePlane, CFSTR("gpu-core-count"), kCFAllocatorDefault,
      kIORegistryIterateRecursively);
  if (ref != NULL) {
    if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
      CFNumberGetValue((CFNumberRef)ref, kCFNumberIntType, &count);
    }
    CFRelease(ref);
  }
  IOObjectRelease(svc);
  return count;
}

// Core topology: IORegistry IOPlatformDevice (E/P/S/M cluster-type) mapped
// mactop-style against hw.perflevel*: on M5+/M6 IORegistry "M" cores are the
// Performance tier and IORegistry "P" cores are the Super tier.
static void compute_static_info(void) {
  memset(hb_hw.model_name, 0, sizeof(hb_hw.model_name));
  size_t sz = sizeof(hb_hw.model_name) - 1;
  if (sysctlbyname("machdep.cpu.brand_string", hb_hw.model_name, &sz, NULL, 0) != 0 ||
      hb_hw.model_name[0] == '\0') {
    snprintf(hb_hw.model_name, sizeof(hb_hw.model_name), "Unknown Model");
  }
  hb_hw.model_name[sizeof(hb_hw.model_name) - 1] = '\0';

  const char *envu = getenv("USER");
  if (envu != NULL && envu[0] != '\0') {
    snprintf(hb_hw.current_user, sizeof(hb_hw.current_user), "%s", envu);
  } else {
    struct passwd *pw = getpwuid(getuid());
    if (pw != NULL && pw->pw_name != NULL) {
      snprintf(hb_hw.current_user, sizeof(hb_hw.current_user), "%s", pw->pw_name);
    } else {
      snprintf(hb_hw.current_user, sizeof(hb_hw.current_user), "unknown");
    }
  }

  int e = 0, p = 0, s = 0, m = 0;
  io_iterator_t iter = 0;
  CFMutableDictionaryRef match = IOServiceMatching("IOPlatformDevice");
  if (match != NULL &&
      IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) ==
          KERN_SUCCESS) {
    io_registry_entry_t entry;
    while ((entry = IOIteratorNext(iter)) != 0) {
      if ((e + p + s + m) < 256) {
        CFMutableDictionaryRef props = NULL;
        if (IORegistryEntryCreateCFProperties(entry, &props, kCFAllocatorDefault,
                                              0) == kIOReturnSuccess &&
            props != NULL) {
          CFTypeRef nameRef = CFDictionaryGetValue(props, CFSTR("name"));
          CFTypeRef clusRef = CFDictionaryGetValue(props, CFSTR("cluster-type"));
          if (nameRef != NULL && CFGetTypeID(nameRef) == CFDataGetTypeID() &&
              CFDataGetLength((CFDataRef)nameRef) >= 3 && clusRef != NULL &&
              CFGetTypeID(clusRef) == CFDataGetTypeID() &&
              CFDataGetLength((CFDataRef)clusRef) >= 1) {
            const char *name = (const char *)CFDataGetBytePtr((CFDataRef)nameRef);
            if (strncmp(name, "cpu", 3) == 0) {
              const char *ct = (const char *)CFDataGetBytePtr((CFDataRef)clusRef);
              switch (ct[0]) {
                case 'E': e++; break;
                case 'P': p++; break;
                case 'S': s++; break;
                case 'M': m++; break;
                default: break;
              }
            }
          }
          CFRelease(props);
        }
      }
      IOObjectRelease(entry);
    }
    IOObjectRelease(iter);
  }

  // Cross-reference sysctl perflevel counts.
  int sysE = 0, sysP = 0, sysS = 0;
  int nperf = 0;
  if (sysctl_int("hw.nperflevels", &nperf) && nperf > 0) {
    for (int i = 0; i < nperf && i < 16; i++) {
      char key[64];
      char nm[64];
      int cnt = 0;
      memset(nm, 0, sizeof(nm));
      snprintf(key, sizeof(key), "hw.perflevel%d.name", i);
      size_t nlen = sizeof(nm) - 1;
      if (sysctlbyname(key, nm, &nlen, NULL, 0) != 0) continue;
      nm[sizeof(nm) - 1] = '\0';
      snprintf(key, sizeof(key), "hw.perflevel%d.logicalcpu", i);
      if (!sysctl_int(key, &cnt)) continue;
      if (strncmp(nm, "Super", 5) == 0) {
        sysS += cnt;
      } else if (strncmp(nm, "Performance", 11) == 0) {
        sysP += cnt;
      } else if (strncmp(nm, "Efficiency", 10) == 0) {
        sysE += cnt;
      } else {
        sysP += cnt;
      }
    }
  } else {
    int v = 0;
    if (sysctl_int("hw.perflevel0.logicalcpu", &v)) sysP = v;
    if (sysctl_int("hw.perflevel1.logicalcpu", &v)) sysE = v;
  }

  // M5+/M6 remap: IORegistry "M" = Performance (P), IORegistry "P" = Super (S).
  if (m > 0) {
    s += p;
    p = m;
  }
  if (e + p + s == 0) {
    e = sysE;
    p = sysP;
    s = sysS;
  }
  hb_hw.e_cores = e;
  hb_hw.p_cores = p;
  hb_hw.s_cores = s;

  int coreCount = 0;
  if (!sysctl_int("machdep.cpu.core_count", &coreCount) || coreCount <= 0) {
    if (!sysctl_int("hw.ncpu", &coreCount) || coreCount <= 0) {
      coreCount = e + p + s;
    }
  }
  hb_hw.total_cores = coreCount;

  hb_hw.gpu_cores = get_gpu_core_count();

  uint64_t mem = 0;
  if (sysctl_u64("hw.memsize", &mem)) hb_hw.total_mem = mem;

  int pgsz = 0;
  if (sysctl_int("hw.pagesize", &pgsz) && pgsz > 0) hb_hw.page_size = (uint64_t)pgsz;

  hb_hw.ready = 1;
}

void hb_ensure_static_info(void) {
  if (!hb_hw.ready) compute_static_info();
}

void hemotop_get_static_info(hemotop_static_info_t *out) {
  if (out == NULL) return;
  memset(out, 0, sizeof(*out));
  hb_ensure_static_info();
  out->total_cores = hb_hw.total_cores;
  out->e_cores = hb_hw.e_cores;
  out->p_cores = hb_hw.p_cores;
  out->s_cores = hb_hw.s_cores;
  out->gpu_cores = hb_hw.gpu_cores;
  out->total_mem_bytes = hb_hw.total_mem;
}

const char *hemotop_model_name(void) {
  hb_ensure_static_info();
  return hb_hw.model_name;
}

const char *hemotop_current_user(void) {
  hb_ensure_static_info();
  return hb_hw.current_user;
}

int32_t hemotop_self_pid(void) { return (int32_t)getpid(); }

int64_t hemotop_now_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

// ===========================================================================
// Lifecycle
// ===========================================================================

int32_t hemotop_init(void) {
  hb_ensure_static_info();
  int ir_ok = (hb_ir_ensure() == 0);
  // SMC can still supply power, temperatures and fans without IOReport.
  hb_smc_ensure();
  hb_smc_load_temp_keys();
  hb_refresh_power_info(1);
  if (ir_ok || hb_smc_is_open()) return 1;
  // Sandboxed sessions can still monitor host load without private sensors.
  host_cpu_load_info_data_t load;
  mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
  if (host_statistics(hb_host_port(), HOST_CPU_LOAD_INFO, (host_info_t)&load,
                      &count) == KERN_SUCCESS)
    return 1;
  hemotop_shutdown();
  return 0;
}

void hemotop_shutdown(void) {
  hemotop_tty_leave();
  hb_tty_reset();
  hb_ir_cleanup_state();
  hb_smc_cleanup();
  hb_hid_cleanup();
  hb_thermal_cleanup();
  hb_proc_cleanup_state();
  hb_net_cleanup_state();
  hb_power_reset();
  hb_sysmetrics_reset();
  if (g_host_port != MACH_PORT_NULL) {
    mach_port_deallocate(mach_task_self(), g_host_port);
    g_host_port = MACH_PORT_NULL;
  }
}
