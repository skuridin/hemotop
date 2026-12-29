// sysmetrics.c - Mach CPU average, unified memory/swap/uptime, network and
// pure-C Wi-Fi/Ethernet link speed, cached IOBlockStorageDriver disk I/O and
// mounted volumes. Strictly read-only; single-threaded.

#include "bridge_internal.h"

#include <ifaddrs.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/processor_info.h>
#include <mach/vm_map.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/route.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// ===========================================================================
// CPU average usage (aggregate host_statistics HOST_CPU_LOAD_INFO delta)
// ===========================================================================

static struct {
  uint32_t prev_load[4];
  int valid;
} g_cpu_avg;

double hemotop_sample_cpu_avg_pct(void) {
  host_cpu_load_info_data_t info;
  memset(&info, 0, sizeof(info));
  mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
  if (host_statistics(hb_host_port(), HOST_CPU_LOAD_INFO, (host_info_t)&info,
                      &count) != KERN_SUCCESS) {
    g_cpu_avg.valid = 0;
    return -1.0;
  }
  uint32_t cur[4] = {info.cpu_ticks[CPU_STATE_USER],
                     info.cpu_ticks[CPU_STATE_SYSTEM],
                     info.cpu_ticks[CPU_STATE_IDLE],
                     info.cpu_ticks[CPU_STATE_NICE]};
  double pct = -1.0;
  if (g_cpu_avg.valid) {
    uint64_t d[4];
    for (int k = 0; k < 4; k++) {
      // Unsigned subtraction handles a 32-bit Mach counter wrapping.
      d[k] = (uint32_t)(cur[k] - g_cpu_avg.prev_load[k]);
    }
    uint64_t total = d[0] + d[1] + d[2] + d[3];
    uint64_t active = d[0] + d[1] + d[3];
    if (total > 0) pct = (double)active / (double)total * 100.0;
  }
  for (int k = 0; k < 4; k++) g_cpu_avg.prev_load[k] = cur[k];
  g_cpu_avg.valid = 1;
  return pct;
}

// ===========================================================================
// Memory / swap / uptime
// ===========================================================================

static struct {
  uint64_t swap_last_ns;
  int swap_valid;
  uint64_t swap_total_bytes;
  uint64_t swap_used_bytes;
} g_mem_cache;

void hemotop_sample_memory(hemotop_mem_sample_t *out) {
  if (out == NULL) return;
  memset(out, 0, sizeof(*out));
  hb_ensure_static_info();
  vm_statistics64_data_t vm;
  memset(&vm, 0, sizeof(vm));
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  if (host_statistics64(hb_host_port(), HOST_VM_INFO64, (host_info64_t)&vm,
                        &count) == KERN_SUCCESS) {
    uint64_t pageSize = hb_hw.page_size;
    uint64_t wired = (uint64_t)vm.wire_count * pageSize;
    uint64_t compressed = (uint64_t)vm.compressor_page_count * pageSize;
    uint64_t anonymous = (uint64_t)vm.internal_page_count * pageSize;
    uint64_t purgeable = (uint64_t)vm.purgeable_count * pageSize;
    uint64_t appMemory = anonymous > purgeable ? anonymous - purgeable : 0;
    // A missing VM snapshot leaves the sample total at zero (unavailable).
    // Installed RAM remains independently available in the static header.
    uint64_t used = appMemory + wired + compressed;
    out->total_bytes = hb_hw.total_mem;
    out->used_bytes = used < hb_hw.total_mem ? used : hb_hw.total_mem;
  }
  uint64_t now = hb_monotonic_ns();
  if (!g_mem_cache.swap_valid || (now - g_mem_cache.swap_last_ns) >= 5000000000ULL) {
    struct xsw_usage xsu;
    memset(&xsu, 0, sizeof(xsu));
    size_t sz = sizeof(xsu);
    if (sysctlbyname("vm.swapusage", &xsu, &sz, NULL, 0) == 0) {
      g_mem_cache.swap_total_bytes = (uint64_t)xsu.xsu_total;
      g_mem_cache.swap_used_bytes = (uint64_t)xsu.xsu_used;
    }
    g_mem_cache.swap_last_ns = now;
    g_mem_cache.swap_valid = 1;
  }
  out->swap_total_bytes = g_mem_cache.swap_total_bytes;
  out->swap_used_bytes = g_mem_cache.swap_used_bytes;
  // Darwin's monotonic clock includes sleep and avoids wall-clock changes.
  struct timespec elapsed;
  if (clock_gettime(CLOCK_MONOTONIC, &elapsed) == 0 && elapsed.tv_sec > 0)
    out->uptime_sec = (uint64_t)elapsed.tv_sec;
}

// ===========================================================================
// Network / disk I/O / Ethernet link speed / volumes
// ===========================================================================

typedef struct {
  char name[MNAMELEN];
  uint64_t total_bytes;
  uint64_t used_bytes;
  uint64_t avail_bytes;
} hemotop_volume_t;

#define HEMOTOP_NET_MAX_IF 128
#define HEMOTOP_DISK_MAX 16
#define HEMOTOP_MAX_VOLUMES 3

typedef struct {
  uint64_t id;
  uint64_t read_bytes;
  uint64_t write_bytes;
} io_counters_t;

typedef struct {
  io_counters_t net_prev[HEMOTOP_NET_MAX_IF];
  int net_prev_count;
  uint64_t prev_ns;
  io_counters_t disk_prev[HEMOTOP_DISK_MAX];
  int disk_prev_count;
  uint64_t disk_ids[HEMOTOP_DISK_MAX];
  hemotop_sysctl_buf_t sysctl;
  io_registry_entry_t disk_entries[HEMOTOP_DISK_MAX];
  int disk_entry_count;
  uint64_t disk_match_ns;
  int disk_entries_valid;
  char wifi_ifname[32];
  int wifi_ifname_checked;
  int eth_speed_cache;
  uint64_t eth_speed_ns;
  int eth_speed_valid;
  hemotop_volume_t volumes[HEMOTOP_MAX_VOLUMES];
  int volume_count;
  uint64_t volumes_ns;
  int volumes_valid;
} hemotop_net_state_t;
static hemotop_net_state_t g_net;

static int should_exclude_iface(const char *name) {
  // Loopback, tunnels and VM links. A physical interface already counts any of
  // their traffic that leaves the Mac.
  static const char *prefixes[] = {"lo",  "utun", "bridge", "gif",  "stf",   "ipsec",
                                   "tun", "tap",  "ppp",    "feth", "vmenet"};
  for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
    if (strncmp(name, prefixes[i], strlen(prefixes[i])) == 0) return 1;
  }
  return 0;
}

// Returns the number of entries written. Failure clears the next baseline.
// Uses a persistent growable buffer: single sysctl per tick, grow & retry only
// on ENOMEM.
static int read_net_counters(io_counters_t *out, int max) {
  int mib[6] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0};
  size_t len = 0;
  if (hb_sysctl_fetch(mib, 6, &g_net.sysctl, 16384, 16u << 20, 0, &len) != 0)
    return 0;
  int count = 0;
  char *next = g_net.sysctl.buf;
  char *lim = g_net.sysctl.buf + len;
  while (next < lim && count < max) {
    size_t rem = (size_t)(lim - next);
    // RTM_NEWADDR records can be much shorter than an interface header.
    // Read the common length/version/type prefix before interpreting a record.
    struct { uint16_t length; uint8_t version, type; } header;
    if (rem < sizeof(header)) break;
    memcpy(&header, next, sizeof(header));
    if (header.length < sizeof(header) || header.length > rem) break;
    const char *record = next;
    next += header.length;
    if (header.type != RTM_IFINFO2) continue;
    struct if_msghdr2 info;
    size_t name_off = sizeof(info) + offsetof(struct sockaddr_dl, sdl_data);
    if (header.length < name_off) continue;
    memcpy(&info, record, sizeof(info));
    if ((info.ifm_flags & IFF_LOOPBACK) != 0) continue;
    const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)(record + sizeof(info));
    if (sdl->sdl_nlen == 0 || name_off + sdl->sdl_nlen > header.length) continue;
    char name[32];
    size_t nlen = sdl->sdl_nlen;
    if (nlen >= sizeof(name)) nlen = sizeof(name) - 1;
    memcpy(name, sdl->sdl_data, nlen);
    name[nlen] = '\0';
    if (should_exclude_iface(name)) continue;
    // RTM_IFINFO2 identifies each interface by its kernel index.
    out[count++] = (io_counters_t){info.ifm_index, info.ifm_data.ifi_ibytes,
                                   info.ifm_data.ifi_obytes};
  }
  return count;
}

static int disk_bytes(CFDictionaryRef stats, CFStringRef key, CFStringRef fallback,
                      uint64_t *out) {
  long long value = 0;
  CFTypeRef ref = CFDictionaryGetValue(stats, key);
  if (!ref) ref = CFDictionaryGetValue(stats, fallback);
  if (!hb_cfnumber_to_ll(ref, &value) || value < 0) return 0;
  *out = (uint64_t)value;
  return 1;
}

static void disk_entries_release(void) {
  for (int i = 0; i < g_net.disk_entry_count; i++) {
    if (g_net.disk_entries[i] != 0) IOObjectRelease(g_net.disk_entries[i]);
    g_net.disk_entries[i] = 0;
  }
  g_net.disk_entry_count = 0;
  g_net.disk_entries_valid = 0;
  g_net.disk_match_ns = 0;
}

static void disk_entries_match_class(const char *cls) {
  CFMutableDictionaryRef match = IOServiceMatching(cls);
  if (match == NULL) return;
  io_iterator_t iter = 0;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) !=
      kIOReturnSuccess)
    return;
  io_registry_entry_t entry;
  while ((entry = IOIteratorNext(iter)) != 0) {
    if (g_net.disk_entry_count < HEMOTOP_DISK_MAX &&
        IORegistryEntryGetRegistryEntryID(entry, &g_net.disk_ids[g_net.disk_entry_count]) ==
            kIOReturnSuccess) {
      g_net.disk_entries[g_net.disk_entry_count++] = entry;
    } else {
      IOObjectRelease(entry);
    }
  }
  IOObjectRelease(iter);
}

// Matches IOBlockStorageDriver (2 physical drives on this M6 instead of 13
// APFS volumes). Falls back to AppleAPFSVolume only if no block driver exists.
static void disk_entries_refresh(void) {
  disk_entries_release();
  disk_entries_match_class("IOBlockStorageDriver");
  if (g_net.disk_entry_count == 0) disk_entries_match_class("AppleAPFSVolume");
  g_net.disk_match_ns = hb_monotonic_ns();
  g_net.disk_entries_valid = 1;
}

// A failed read drops only that device's baseline. The next valid snapshot
// seeds it again, including after a rematch or a change in enumeration order.
static int read_disk_counters(io_counters_t *cur, uint64_t now) {
  if (!g_net.disk_entries_valid || g_net.disk_entry_count == 0 ||
      (now - g_net.disk_match_ns) >= 60000000000ULL) {
    disk_entries_refresh();
  }
  int count = 0;
  for (int i = 0; i < g_net.disk_entry_count; i++) {
    CFTypeRef stats = IORegistryEntryCreateCFProperty(
        g_net.disk_entries[i], CFSTR("Statistics"), kCFAllocatorDefault, 0);
    if (!stats) {
      g_net.disk_entries_valid = 0;
      continue;
    }
    io_counters_t *d = &cur[count];
    if (CFGetTypeID(stats) == CFDictionaryGetTypeID() &&
        disk_bytes(stats, CFSTR("Bytes (Read)"), CFSTR("Bytes read from block device"),
                   &d->read_bytes) &&
        disk_bytes(stats, CFSTR("Bytes (Write)"), CFSTR("Bytes written to block device"),
                   &d->write_bytes)) {
      d->id = g_net.disk_ids[i];
      count++;
    }
    CFRelease(stats);
  }
  return count;
}

// `max` is the counter's largest value. A backwards step is a wrap if the distance
// around is at most half the range, otherwise a reset, which returns 0.
static int counter_delta(uint64_t cur, uint64_t prev, uint64_t max, uint64_t *delta) {
  *delta = cur - prev;
  if (cur >= prev) return 1;
  *delta &= max;
  return *delta <= max / 2;
}

// Match devices before aggregating. New and reset counters seed the next
// interval, missing ones drop out, and zero means at least one measured delta.
static void counter_rates(const io_counters_t *cur, int count, uint64_t max,
                          io_counters_t *prev, int *prev_count, double dt,
                          double *read_rate, double *write_rate) {
  double rd = 0.0, wr = 0.0;
  int matched = 0;
  for (int i = 0; i < count; i++) {
    for (int j = 0; j < *prev_count; j++) {
      if (cur[i].id != prev[j].id) continue;
      uint64_t read, written;
      if (counter_delta(cur[i].read_bytes, prev[j].read_bytes, max, &read) &&
          counter_delta(cur[i].write_bytes, prev[j].write_bytes, max, &written)) {
        rd += (double)read;
        wr += (double)written;
        matched = 1;
      }
      break;
    }
  }
  *read_rate = matched && dt > 0.0 ? rd / dt : -1.0;
  *write_rate = matched && dt > 0.0 ? wr / dt : -1.0;
  memcpy(prev, cur, (size_t)count * sizeof(*cur));
  *prev_count = count;
}

static int ifm_subtype_to_mbps(int subtype) {
  switch (subtype) {
    case IFM_10_T: return 10;
    case IFM_100_TX: return 100;
    case IFM_1000_T:
    case IFM_1000_SX:
    case IFM_1000_LX:
    case IFM_1000_CX: return 1000;
#ifdef IFM_2500_T
    case IFM_2500_T: return 2500;
#endif
#ifdef IFM_2500_SX
    case IFM_2500_SX: return 2500;
#endif
#ifdef IFM_5000_T
    case IFM_5000_T: return 5000;
#endif
#ifdef IFM_10G_T
    case IFM_10G_T: return 10000;
#endif
#ifdef IFM_10G_SR
    case IFM_10G_SR: return 10000;
#endif
#ifdef IFM_10G_LR
    case IFM_10G_LR: return 10000;
#endif
    default: return 0;
  }
}

// Finds the BSD interface name for IOKit class `cls`. With `require_infra` the
// service's IO80211InterfaceRole must be "Infrastructure" (IOUserNetworkWLAN).
static void find_wifi_ifname(const char *cls, int require_infra) {
  CFMutableDictionaryRef match = IOServiceMatching(cls);
  if (match == NULL) return;
  io_iterator_t iter = 0;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) !=
      KERN_SUCCESS)
    return;
  io_registry_entry_t svc;
  while ((svc = IOIteratorNext(iter)) != 0) {
    if (g_net.wifi_ifname[0] == '\0') {
      int eligible = !require_infra;
      if (require_infra) {
        CFTypeRef roleRef = IORegistryEntryCreateCFProperty(
            svc, CFSTR("IO80211InterfaceRole"), kCFAllocatorDefault, 0);
        if (roleRef != NULL) {
          char role[64];
          role[0] = '\0';
          if (CFGetTypeID(roleRef) == CFStringGetTypeID()) {
            hb_cf_to_cstr((CFStringRef)roleRef, role, sizeof(role));
          }
          CFRelease(roleRef);
          eligible = (strcmp(role, "Infrastructure") == 0);
        }
      }
      if (eligible) {
        CFTypeRef nameRef = NULL;
        if (!require_infra) {
          nameRef = IORegistryEntryCreateCFProperty(
              svc, CFSTR("BSD Name"), kCFAllocatorDefault, 0);
        }
        if (nameRef == NULL) {
          nameRef = IORegistryEntrySearchCFProperty(
              svc, kIOServicePlane, CFSTR("BSD Name"), kCFAllocatorDefault,
              kIORegistryIterateRecursively);
        }
        if (nameRef != NULL) {
          if (CFGetTypeID(nameRef) == CFStringGetTypeID()) {
            hb_cf_to_cstr((CFStringRef)nameRef, g_net.wifi_ifname,
                       sizeof(g_net.wifi_ifname));
          }
          CFRelease(nameRef);
        }
      }
    }
    IOObjectRelease(svc);
  }
  IOObjectRelease(iter);
}

// Discovers the Wi-Fi BSD interface name once via IOKit (macOS 15-27
// IOUserNetworkWLAN first, legacy IO80211Interface fallback).
static void ensure_wifi_ifname(void) {
  if (g_net.wifi_ifname_checked) return;
  g_net.wifi_ifname_checked = 1;
  g_net.wifi_ifname[0] = '\0';
  find_wifi_ifname("IOUserNetworkWLAN", 1);
  if (g_net.wifi_ifname[0] == '\0') find_wifi_ifname("IO80211Interface", 0);
}

static int read_eth_speed_mbps(void) {
  ensure_wifi_ifname();
  int sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock < 0) return 0;
  struct ifaddrs *ifap = NULL;
  if (getifaddrs(&ifap) != 0) {
    close(sock);
    return 0;
  }
  int best = 0;
  int wifi_active = 0;
  if (g_net.wifi_ifname[0] != '\0') {
    struct ifmediareq wmr;
    memset(&wmr, 0, sizeof(wmr));
    snprintf(wmr.ifm_name, sizeof(wmr.ifm_name), "%s", g_net.wifi_ifname);
    if (ioctl(sock, SIOCGIFMEDIA, &wmr) == 0 &&
        (wmr.ifm_status & IFM_AVALID) && (wmr.ifm_status & IFM_ACTIVE)) {
      wifi_active = 1;
    }
  }
  char seen[16][32];
  int seenCount = 0;
  for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
    if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_LINK) continue;
    if (strncmp(ifa->ifa_name, "en", 2) != 0) continue;
    if (g_net.wifi_ifname[0] != '\0' &&
        strcmp(ifa->ifa_name, g_net.wifi_ifname) == 0)
      continue;
    int dup = 0;
    for (int i = 0; i < seenCount; i++) {
      if (strcmp(seen[i], ifa->ifa_name) == 0) {
        dup = 1;
        break;
      }
    }
    if (dup) continue;
    if (seenCount < 16) snprintf(seen[seenCount++], sizeof(seen[0]), "%s", ifa->ifa_name);
    struct ifmediareq ifmr;
    memset(&ifmr, 0, sizeof(ifmr));
    snprintf(ifmr.ifm_name, sizeof(ifmr.ifm_name), "%s", ifa->ifa_name);
    if (ioctl(sock, SIOCGIFMEDIA, &ifmr) < 0) continue;
    if ((ifmr.ifm_status & IFM_AVALID) == 0) continue;
    if ((ifmr.ifm_status & IFM_ACTIVE) != 0 &&
        IFM_TYPE(ifmr.ifm_active) == IFM_IEEE80211)
      wifi_active = 1;
    if (IFM_TYPE(ifmr.ifm_active) != IFM_ETHER) continue;
    if ((ifmr.ifm_status & IFM_ACTIVE) == 0) continue;
    int speed = ifm_subtype_to_mbps(IFM_SUBTYPE(ifmr.ifm_active));
    if (speed > best) best = speed;
  }
  freeifaddrs(ifap);
  close(sock);
  if (best > 0) return best;
  if (wifi_active) return -1;
  return 0;
}

static int get_eth_speed_cached(void) {
  uint64_t now = hb_monotonic_ns();
  if (!g_net.eth_speed_valid || (now - g_net.eth_speed_ns) >= 5000000000ULL) {
    g_net.eth_speed_cache = read_eth_speed_mbps();
    g_net.eth_speed_ns = now;
    g_net.eth_speed_valid = 1;
  }
  return g_net.eth_speed_cache;
}

// ---- volumes ----------------------------------------------------------------

static void scan_volumes(void) {
  uint64_t now = hb_monotonic_ns();
  if (g_net.volumes_valid && (now - g_net.volumes_ns) < 5000000000ULL) return;
  g_net.volumes_ns = now;
  g_net.volumes_valid = 1;
  g_net.volume_count = 0;
  memset(g_net.volumes, 0, sizeof(g_net.volumes));
  struct statfs *mntbuf = NULL;
  int n = getmntinfo(&mntbuf, MNT_NOWAIT);
  if (n <= 0 || mntbuf == NULL) return;
  static const char *excluded[] = {
      "/Volumes/Recovery", "/Volumes/Preboot", "/Volumes/VM", "/Volumes/Update",
      "/Volumes/xarts",    "/Volumes/iSCPreboot", "/Volumes/Hardware"};
  char seenDev[64][256];
  int seenCount = 0;
  for (int i = 0; i < n && g_net.volume_count < HEMOTOP_MAX_VOLUMES; i++) {
    const char *mnt = mntbuf[i].f_mntonname;
    const char *dev = mntbuf[i].f_mntfromname;
    if (strcmp(mnt, "/") != 0 && strncmp(mnt, "/Volumes/", 9) != 0) continue;
    int excludedHit = 0;
    for (size_t k = 0; k < sizeof(excluded) / sizeof(excluded[0]); k++) {
      if (strcmp(mnt, excluded[k]) == 0) {
        excludedHit = 1;
        break;
      }
    }
    if (excludedHit) continue;
    int dup = 0;
    for (int k = 0; k < seenCount; k++) {
      if (strcmp(seenDev[k], dev) == 0) {
        dup = 1;
        break;
      }
    }
    if (dup) continue;
    // statfs can block on an unreachable server. Keep the kernel's cached sizes
    // for network volumes and refresh local ones only.
    struct statfs buf = mntbuf[i];
    if ((buf.f_flags & MNT_LOCAL) != 0 && statfs(mnt, &buf) != 0) continue;
    uint64_t total = (uint64_t)buf.f_blocks * (uint64_t)buf.f_bsize;
    uint64_t freed = (uint64_t)buf.f_bfree * (uint64_t)buf.f_bsize;
    uint64_t avail = (uint64_t)buf.f_bavail * (uint64_t)buf.f_bsize;
    if (total == 0) continue;
    uint64_t used = total >= freed ? total - freed : 0;
    if (seenCount < 64) snprintf(seenDev[seenCount++], sizeof(seenDev[0]), "%s", dev);
    hemotop_volume_t *v = &g_net.volumes[g_net.volume_count++];
    snprintf(v->name, sizeof(v->name), "%s", strcmp(mnt, "/") == 0 ? "Mac HD" : mnt + 9);
    v->total_bytes = total;
    v->used_bytes = used;
    v->avail_bytes = avail;
  }
}

const char *hemotop_volume_name(int32_t idx) {
  if (idx < 0 || idx >= g_net.volume_count) return "";
  return g_net.volumes[idx].name;
}

void hemotop_volume_bytes(int32_t idx, hemotop_volume_bytes_t *out) {
  if (out == NULL) return;
  memset(out, 0, sizeof(*out));
  if (idx < 0 || idx >= g_net.volume_count) return;
  out->total_bytes = g_net.volumes[idx].total_bytes;
  out->used_bytes = g_net.volumes[idx].used_bytes;
  out->avail_bytes = g_net.volumes[idx].avail_bytes;
}

void hemotop_sample_net_disk(hemotop_net_disk_sample_t *out) {
  if (out == NULL) return;
  memset(out, 0, sizeof(*out));
  uint64_t now = hb_monotonic_ns();

  double dt = now > g_net.prev_ns ? (double)(now - g_net.prev_ns) / 1e9 : 0.0;
  g_net.prev_ns = now;
  io_counters_t cur[HEMOTOP_NET_MAX_IF];
  int count = read_net_counters(cur, HEMOTOP_NET_MAX_IF);
  // macOS truncates the interface byte counts it gives ordinary processes to 32 bits.
  counter_rates(cur, count, UINT32_MAX, g_net.net_prev, &g_net.net_prev_count, dt,
                &out->net_in_bps, &out->net_out_bps);

  count = read_disk_counters(cur, now);
  counter_rates(cur, count, UINT64_MAX, g_net.disk_prev, &g_net.disk_prev_count, dt,
                &out->disk_read_kbs, &out->disk_write_kbs);
  if (out->disk_read_kbs >= 0.0) {
    out->disk_read_kbs /= 1024.0;
    out->disk_write_kbs /= 1024.0;
  }

  out->eth_speed_mbps = get_eth_speed_cached();

  scan_volumes();
  out->volume_count = g_net.volume_count;
}

void hb_net_cleanup_state(void) {
  disk_entries_release();
  hb_sysctl_buf_free(&g_net.sysctl);
  memset(&g_net, 0, sizeof(g_net));
}

void hb_sysmetrics_reset(void) {
  memset(&g_cpu_avg, 0, sizeof(g_cpu_avg));
  memset(&g_mem_cache, 0, sizeof(g_mem_cache));
}
