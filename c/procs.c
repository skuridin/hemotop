// procs.c - Read-only process sampler: KERN_PROC_ALL, proc_pid_rusage
// (RUSAGE_INFO_V2) with an EPERM negative cache, and idle-GPU-aware AGX GPU
// attribution. Single-threaded.

#include "bridge_internal.h"

#include <errno.h>
#include <libproc.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>

// ===========================================================================
// Processes (strictly read-only)
// ===========================================================================

#define HEMOTOP_USER_CACHE_MAX 128

// One process in one tick. The previous tick's rows supply every baseline.
typedef struct {
  int32_t pid;
  int32_t usage_flags;
  uint32_t uid;
  uint64_t start_usec;
  uint64_t sampled_ns; // 0 = usage unavailable; zero CPU time is valid
  uint64_t retry_tick; // after EPERM, skip proc_pid_rusage until this tick
  uint64_t mem_kib;
  uint64_t time_ns;
  uint64_t gpu_time_ns;      // accumulated at the last AGX scan, 0 = no client
  uint64_t gpu_prev_time_ns; // the same at the scan before
  double cpu_pct;
  double gpu_ms_per_s;
  char command[128];
} hemotop_proc_row_t;

// ---- open-addressed PID -> slot hash map (power-of-two, auto-grow) --------
typedef struct {
  int32_t *keys; // -1 = empty
  int32_t *vals;
  int cap;
} pid_map_t;

typedef struct {
  hemotop_proc_row_t *rows;
  int count;
  int cap;
  pid_map_t map; // PID -> row
} hemotop_proc_table_t;

typedef struct {
  uint32_t uid;
  char name[32];
  int valid;
} hemotop_user_cache_entry_t;

typedef struct {
  hemotop_proc_table_t cur; // snapshot read by the getters
  hemotop_proc_table_t prev;
  hemotop_sysctl_buf_t sysctl;
  uint64_t tick;
  hemotop_user_cache_entry_t user_cache[HEMOTOP_USER_CACHE_MAX];
  int gpu_client_count;
  uint64_t gpu_scan_ns;
  io_service_t gpu_accel;
} hemotop_proc_state_t;
static hemotop_proc_state_t g_proc;

static uint32_t pid_hash32(int32_t pid) {
  uint32_t x = (uint32_t)pid;
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

static int pid_map_reserve(pid_map_t *m, int mincap) {
  int cap = 256;
  while (cap < mincap) cap <<= 1;
  if (m->cap >= cap) return 1;
  int32_t *nk = (int32_t *)malloc((size_t)cap * sizeof(int32_t));
  int32_t *nv = (int32_t *)malloc((size_t)cap * sizeof(int32_t));
  if (nk == NULL || nv == NULL) {
    free(nk);
    free(nv);
    return 0;
  }
  free(m->keys);
  free(m->vals);
  m->keys = nk;
  m->vals = nv;
  m->cap = cap;
  return 1;
}

static void pid_map_clear(pid_map_t *m) {
  if (m->keys == NULL) return;
  for (int i = 0; i < m->cap; i++) m->keys[i] = -1;
}

static void pid_map_put(pid_map_t *m, int32_t pid, int32_t val) {
  if (m->cap == 0) return;
  uint32_t mask = (uint32_t)m->cap - 1;
  uint32_t idx = pid_hash32(pid) & mask;
  for (int probe = 0; probe < m->cap; probe++) {
    if (m->keys[idx] == -1) {
      m->keys[idx] = pid;
      m->vals[idx] = val;
      return;
    }
    if (m->keys[idx] == pid) {
      m->vals[idx] = val;
      return;
    }
    idx = (idx + 1) & mask;
  }
}

static int pid_map_get(const pid_map_t *m, int32_t pid) {
  if (m->cap == 0) return -1;
  uint32_t mask = (uint32_t)m->cap - 1;
  uint32_t idx = pid_hash32(pid) & mask;
  for (int probe = 0; probe < m->cap; probe++) {
    if (m->keys[idx] == -1) return -1;
    if (m->keys[idx] == pid) return m->vals[idx];
    idx = (idx + 1) & mask;
  }
  return -1;
}

static const char *uid_to_name(uint32_t uid) {
  for (int i = 0; i < HEMOTOP_USER_CACHE_MAX; i++) {
    if (g_proc.user_cache[i].valid && g_proc.user_cache[i].uid == uid) return g_proc.user_cache[i].name;
  }
  char buf[32];
  struct passwd *pw = getpwuid((uid_t)uid);
  if (pw != NULL && pw->pw_name != NULL) {
    hb_copy_bounded(buf, sizeof(buf), pw->pw_name, SIZE_MAX);
  } else {
    snprintf(buf, sizeof(buf), "%u", uid);
  }
  int slot = -1;
  for (int i = 0; i < HEMOTOP_USER_CACHE_MAX; i++) {
    if (!g_proc.user_cache[i].valid) {
      slot = i;
      break;
    }
  }
  if (slot < 0) slot = (int)(uid % HEMOTOP_USER_CACHE_MAX);
  g_proc.user_cache[slot].uid = uid;
  g_proc.user_cache[slot].valid = 1;
  hb_copy_bounded(g_proc.user_cache[slot].name, sizeof(g_proc.user_cache[slot].name),
               buf, SIZE_MAX);
  return g_proc.user_cache[slot].name;
}

static uint64_t sum_gpu_app_usage(CFArrayRef appUsage) {
  if (appUsage == NULL || CFGetTypeID(appUsage) != CFArrayGetTypeID()) return 0;
  uint64_t total = 0;
  CFIndex count = CFArrayGetCount(appUsage);
  for (CFIndex i = 0; i < count; i++) {
    CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(appUsage, i);
    if (entry == NULL || CFGetTypeID(entry) != CFDictionaryGetTypeID()) continue;
    long long gpuTime = 0;
    if (hb_cfnumber_to_ll(CFDictionaryGetValue(entry, CFSTR("accumulatedGPUTime")), &gpuTime) &&
        gpuTime > 0) {
      total += (uint64_t)gpuTime;
    }
  }
  return total;
}

// Adds the accumulated GPU time of every AGXDeviceUserClient child of
// AGXAccelerator to its process row and returns the number of clients with GPU
// time. Caches the accelerator handle and reads single properties, never whole
// tables.
static int gpu_add_client_times(void) {
  if (g_proc.gpu_accel == 0) {
    CFMutableDictionaryRef match = IOServiceMatching("AGXAccelerator");
    if (match == NULL) return 0;
    g_proc.gpu_accel = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (g_proc.gpu_accel == 0) return 0;
  }
  io_iterator_t childIter = 0;
  if (IORegistryEntryGetChildIterator(g_proc.gpu_accel, kIOServicePlane, &childIter) !=
      kIOReturnSuccess) {
    IOObjectRelease(g_proc.gpu_accel);
    g_proc.gpu_accel = 0;
    return 0;
  }
  int count = 0;
  io_registry_entry_t child;
  while ((child = IOIteratorNext(childIter)) != 0) {
    io_name_t className;
    IOObjectGetClass(child, className);
    if (strncmp(className, "AGXDeviceUserClient", 19) != 0) {
      IOObjectRelease(child);
      continue;
    }
    int pid = -1;
    CFTypeRef creatorRef = IORegistryEntryCreateCFProperty(
        child, CFSTR("IOUserClientCreator"), kCFAllocatorDefault, 0);
    if (creatorRef != NULL) {
      if (CFGetTypeID(creatorRef) == CFStringGetTypeID()) {
        char buf[256];
        buf[0] = '\0';
        hb_cf_to_cstr((CFStringRef)creatorRef, buf, sizeof(buf));
        if (sscanf(buf, "pid %d,", &pid) != 1) pid = -1;
      }
      CFRelease(creatorRef);
    }
    int row = pid > 0 ? pid_map_get(&g_proc.cur.map, pid) : -1;
    if (row >= 0) {
      CFTypeRef appRef = IORegistryEntryCreateCFProperty(
          child, CFSTR("AppUsage"), kCFAllocatorDefault, 0);
      if (appRef != NULL) {
        uint64_t gpuTime = sum_gpu_app_usage((CFArrayRef)appRef);
        if (gpuTime > 0) {
          g_proc.cur.rows[row].gpu_time_ns += gpuTime;
          count++;
        }
        CFRelease(appRef);
      }
    }
    IOObjectRelease(child);
  }
  IOObjectRelease(childIter);
  return count;
}

static int pcomm_matches_prefix(const char *full, const char *pcomm) {
  if (full == NULL || pcomm == NULL || full[0] == '\0') return 0;
  size_t n = strnlen(pcomm, 16);
  return n <= strlen(full) && strncmp(full, pcomm, n) == 0;
}

// Resolves the displayed command for one process: reuses the previous command
// when the 16-byte p_comm prefix still matches, else prefers the proc_pidpath
// basename over p_comm.
static void resolve_proc_command(int32_t pid, const struct kinfo_proc *kp,
                                 const hemotop_proc_row_t *prev, char *out,
                                 size_t out_size) {
  if (prev != NULL && pcomm_matches_prefix(prev->command, kp->kp_proc.p_comm)) {
    hb_copy_bounded(out, out_size, prev->command, out_size - 1);
    return;
  }
  hb_copy_bounded(out, out_size, kp->kp_proc.p_comm, 16);
  char pathbuf[PROC_PIDPATHINFO_MAXSIZE];
  int plen = proc_pidpath(pid, pathbuf, sizeof(pathbuf));
  if (plen > 0) {
    pathbuf[sizeof(pathbuf) - 1] = '\0';
    const char *base = strrchr(pathbuf, '/');
    base = base ? base + 1 : pathbuf;
    hb_copy_bounded(out, out_size, base, out_size - 1);
  }
}

// Releases every process-sampler allocation (sysctl buffer, row tables, PID
// maps) so init->sample->shutdown is leak-free.
void hb_proc_cleanup_state(void) {
  if (g_proc.gpu_accel != 0) IOObjectRelease(g_proc.gpu_accel);
  free(g_proc.cur.map.keys);
  free(g_proc.cur.map.vals);
  free(g_proc.prev.map.keys);
  free(g_proc.prev.map.vals);
  free(g_proc.cur.rows);
  free(g_proc.prev.rows);
  hb_sysctl_buf_free(&g_proc.sysctl);
  memset(&g_proc, 0, sizeof(g_proc));
}

// Empties `t` and makes room for `rows` processes, with slack for new ones.
static int proc_table_reset(hemotop_proc_table_t *t, int rows) {
  t->count = 0;
  if (!pid_map_reserve(&t->map, rows * 2 + 32)) return 0;
  pid_map_clear(&t->map);
  if (t->cap >= rows) return 1;
  free(t->rows);
  t->cap = 0;
  t->rows = (hemotop_proc_row_t *)malloc((size_t)(rows + 64) * sizeof(*t->rows));
  if (t->rows == NULL) return 0;
  t->cap = rows + 64;
  return 1;
}

// Per-process GPU usage, scaled to the system GPU percentage. Skips the AGX
// scan while the system GPU is idle (<= 0.01%). A 5 s rebaseline keeps the
// first active tick clean.
static void proc_apply_gpu_usage(double sys_gpu_pct, uint64_t now_ns) {
  uint64_t elapsed_ns = now_ns - g_proc.gpu_scan_ns;
  if (sys_gpu_pct <= 0.01 && g_proc.gpu_client_count > 0 && elapsed_ns < 5000000000ULL) return;

  hemotop_proc_table_t *cur = &g_proc.cur;
  for (int i = 0; i < cur->count; i++) {
    cur->rows[i].gpu_prev_time_ns = cur->rows[i].gpu_time_ns;
    cur->rows[i].gpu_time_ns = 0;
  }
  g_proc.gpu_client_count = gpu_add_client_times();
  g_proc.gpu_scan_ns = now_ns;
  if (elapsed_ns == 0) return;

  double total_ms = 0.0;
  for (int i = 0; i < cur->count; i++) {
    hemotop_proc_row_t *r = &cur->rows[i];
    if (r->gpu_prev_time_ns == 0 || r->gpu_time_ns < r->gpu_prev_time_ns) continue;
    r->gpu_ms_per_s =
        (double)(r->gpu_time_ns - r->gpu_prev_time_ns) * 1000.0 / (double)elapsed_ns;
    total_ms += r->gpu_ms_per_s;
  }
  double total_pct = total_ms / 10.0;
  if (total_pct <= 0.01 || sys_gpu_pct <= 0.01) return;
  for (int i = 0; i < cur->count; i++) cur->rows[i].gpu_ms_per_s *= sys_gpu_pct / total_pct;
}

int32_t hemotop_sample_processes(double sys_gpu_pct) {
  hb_ensure_static_info();
  g_proc.tick++;
  uint64_t now_ns = hb_monotonic_ns();

  // Single KERN_PROC_ALL sysctl into a persistent growable buffer; grow and
  // retry only on ENOMEM.
  int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
  size_t bufsize = 0;
  if (hb_sysctl_fetch(mib, 3, &g_proc.sysctl, 1u << 20, 64u << 20,
                   (size_t)sizeof(struct kinfo_proc) * 64, &bufsize) != 0)
    return 0;
  int kpCount = (int)(bufsize / sizeof(struct kinfo_proc));

  // Reuse the older table for this tick. The last snapshot becomes the baseline
  // only once nothing can fail.
  if (!proc_table_reset(&g_proc.prev, kpCount)) return 0;
  hemotop_proc_table_t reused = g_proc.prev;
  g_proc.prev = g_proc.cur;
  g_proc.cur = reused;

  if (hb_tb.denom == 0) {
    mach_timebase_info(&hb_tb);
    if (hb_tb.denom == 0) hb_tb.denom = 1;
  }

  struct kinfo_proc *kps = (struct kinfo_proc *)g_proc.sysctl.buf;
  for (int i = 0; i < kpCount; i++) {
    struct kinfo_proc *kp = &kps[i];
    int32_t pid = (int32_t)kp->kp_proc.p_pid;
    if (pid == 0) continue;
    uint64_t startUsec = (uint64_t)kp->kp_proc.p_un.__p_starttime.tv_sec * 1000000ULL +
                         (uint64_t)kp->kp_proc.p_un.__p_starttime.tv_usec;

    int prevIdx = pid_map_get(&g_proc.prev.map, pid);
    const hemotop_proc_row_t *prev = prevIdx >= 0 ? &g_proc.prev.rows[prevIdx] : NULL;
    if (prev != NULL && prev->start_usec != startUsec) prev = NULL; // reused PID

    pid_map_put(&g_proc.cur.map, pid, g_proc.cur.count);
    hemotop_proc_row_t *r = &g_proc.cur.rows[g_proc.cur.count++];
    memset(r, 0, sizeof(*r));
    r->pid = pid;
    r->uid = (uint32_t)kp->kp_eproc.e_ucred.cr_uid;
    r->start_usec = startUsec;
    r->gpu_time_ns = prev != NULL ? prev->gpu_time_ns : 0;
    resolve_proc_command(pid, kp, prev, r->command, sizeof(r->command));

    // Processes of other users fail with EPERM. Retry every 10 ticks instead of
    // making hundreds of failing kernel calls each second.
    if (prev != NULL && g_proc.tick < prev->retry_tick) {
      r->retry_tick = prev->retry_tick;
      continue;
    }
    struct rusage_info_v2 ri;
    if (proc_pid_rusage(pid, RUSAGE_INFO_V2, (rusage_info_t *)&ri) != 0) {
      if (errno == EPERM || errno == EACCES) r->retry_tick = g_proc.tick + 10;
      continue;
    }
    uint64_t rawTime = ri.ri_user_time + ri.ri_system_time;
    r->time_ns = (uint64_t)((__uint128_t)rawTime * hb_tb.numer / hb_tb.denom);
    r->mem_kib = (ri.ri_phys_footprint != 0 ? ri.ri_phys_footprint : ri.ri_resident_size) / 1024;
    r->sampled_ns = now_ns;
    r->usage_flags = HEMOTOP_PROC_USAGE_VALID;
    if (prev != NULL && prev->sampled_ns != 0 && now_ns > prev->sampled_ns &&
        r->time_ns >= prev->time_ns) {
      r->usage_flags |= HEMOTOP_PROC_CPU_DELTA_VALID;
      r->cpu_pct = (double)(r->time_ns - prev->time_ns) /
                   (double)(now_ns - prev->sampled_ns) * 100.0;
    }
  }

  proc_apply_gpu_usage(sys_gpu_pct, now_ns);
  return g_proc.cur.count;
}

void hemotop_process_get(int32_t idx, hemotop_proc_entry_t *out) {
  if (out == NULL) return;
  memset(out, 0, sizeof(*out));
  if (idx < 0 || idx >= g_proc.cur.count) return;
  const hemotop_proc_row_t *s = &g_proc.cur.rows[idx];
  out->pid = s->pid;
  out->usage_flags = s->usage_flags;
  out->mem_kib = s->mem_kib;
  out->cpu_pct = s->cpu_pct;
  out->gpu_ms_per_s = s->gpu_ms_per_s;
  out->cpu_time_sec = (double)s->time_ns / 1e9;
}

const char *hemotop_process_user(int32_t idx) {
  if (idx < 0 || idx >= g_proc.cur.count) return "";
  return uid_to_name(g_proc.cur.rows[idx].uid);
}

const char *hemotop_process_command(int32_t idx) {
  if (idx < 0 || idx >= g_proc.cur.count) return "";
  return g_proc.cur.rows[idx].command;
}
