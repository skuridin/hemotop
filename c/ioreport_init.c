// ioreport_init.c - IOReport dynamic loading (dlopen/dlsym), ANE service
// discovery, subscription setup, static channel/state table construction,
// and cleanup. Strictly read-only; single-threaded.

#include "bridge_internal.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

hemotop_ir_api_t hb_ir_api;
mach_timebase_info_data_t hb_tb;
hemotop_ir_state_t hb_ir_state = {.ane_svc_count = -1};

// ---- pmgr frequency tables --------------------------------------------------

static void parse_freq_data(CFDataRef data, uint32_t *outFreqs, int *outCount) {
  if (data == NULL) return;
  CFIndex len = CFDataGetLength(data);
  const uint8_t *bytes = CFDataGetBytePtr(data);
  int totalEntries = (int)(len / 8);
  *outCount = 0;
  for (int i = 0; i < totalEntries && *outCount < IR_MAX_FREQS; i++) {
    uint32_t freq = 0;
    memcpy(&freq, bytes + (i * 8), 4);
    uint32_t freqMHz;
    if (freq >= 100000000u) {
      freqMHz = freq / 1000000u; // Hz format (M1-M4)
    } else if (freq >= 100000u) {
      freqMHz = freq / 1000u; // kHz format (M5+)
    } else {
      freqMHz = 0; // leading zero placeholder entry
    }
    if (freqMHz > 0) outFreqs[(*outCount)++] = freqMHz;
  }
}

static const char *const k_ecpu_freq_keys[] = {"voltage-states1-sram",
                                               "voltage-states9-sram"};
static const char *const k_pcpu_freq_keys[] = {"voltage-states5-sram"};
static const char *const k_scpu_freq_keys[] = {"voltage-states22-sram",
                                               "voltage-states23-sram",
                                               "voltage-states3-sram"};
static const char *const k_gpu_freq_keys[] = {"voltage-states9-sram",
                                              "voltage-states9"};

// Returns the CFData property `key_name` from `props`, or NULL.
static CFDataRef pmgr_prop_data(CFDictionaryRef props, const char *key_name) {
  CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, key_name,
                                              kCFStringEncodingUTF8);
  if (key == NULL) return NULL;
  CFTypeRef v = CFDictionaryGetValue(props, key);
  CFRelease(key);
  if (v != NULL && CFGetTypeID(v) == CFDataGetTypeID()) return (CFDataRef)v;
  return NULL;
}

// Parses the first candidate key that yields at least one valid frequency.
static void parse_freq_keys(CFDictionaryRef props, const char *const *keys,
                            size_t nkeys, uint32_t *outFreqs, int *outCount) {
  for (size_t i = 0; i < nkeys && *outCount == 0; i++) {
    parse_freq_data(pmgr_prop_data(props, keys[i]), outFreqs, outCount);
  }
}

// GPU table fallback when no exact voltage-states9 key exists: picks the
// voltage-states* table with the smallest non-zero maximum frequency.
static void parse_gpu_freq_fallback(CFDictionaryRef props) {
  CFIndex count = CFDictionaryGetCount(props);
  if (count <= 0 || count >= 512) return;
  const void *keys[512];
  const void *values[512];
  CFDictionaryGetKeysAndValues(props, keys, values);
  int bestMax = 0x7fffffff;
  for (CFIndex i = 0; i < count; i++) {
    char keyName[128];
    keyName[0] = '\0';
    hb_cf_to_cstr((CFStringRef)keys[i], keyName, sizeof(keyName));
    if (strncmp(keyName, "voltage-states", 14) != 0) continue;
    CFTypeRef v = (CFTypeRef)values[i];
    if (v == NULL || CFGetTypeID(v) != CFDataGetTypeID()) continue;
    uint32_t freqs[IR_MAX_FREQS];
    int n = 0;
    parse_freq_data((CFDataRef)v, freqs, &n);
    if (n == 0) continue;
    int maxFreq = 0;
    for (int j = 0; j < n; j++) {
      if ((int)freqs[j] > maxFreq) maxFreq = (int)freqs[j];
    }
    if (maxFreq > 0 && maxFreq < bestMax) {
      bestMax = maxFreq;
      memcpy(hb_ir_state.gpu_freqs, freqs, (size_t)n * sizeof(freqs[0]));
      hb_ir_state.gpu_freq_count = n;
    }
  }
}

static void load_frequency_tables(void) {
  int need_cpu = hb_ir_state.ecpu_freq_count == 0 ||
                 hb_ir_state.pcpu_freq_count == 0 ||
                 (hb_hw.s_cores > 0 && hb_ir_state.scpu_freq_count == 0);
  if (!need_cpu && hb_ir_state.gpu_freq_count > 0) return;
  io_iterator_t iterator = 0;
  CFMutableDictionaryRef match = IOServiceMatching("AppleARMIODevice");
  if (match == NULL ||
      IOServiceGetMatchingServices(kIOMainPortDefault, match, &iterator) !=
          kIOReturnSuccess) {
    return;
  }
  io_object_t entry;
  while ((entry = IOIteratorNext(iterator)) != 0) {
    io_name_t name;
    IORegistryEntryGetName(entry, name);
    int isPmgr = strncmp(name, "pmgr", 4) == 0;
    if (isPmgr || strcmp(name, "clpc") == 0) {
      CFMutableDictionaryRef properties = NULL;
      if (IORegistryEntryCreateCFProperties(entry, &properties, kCFAllocatorDefault,
                                            0) == kIOReturnSuccess &&
          properties != NULL) {
        if (isPmgr) {
          parse_freq_keys(properties, k_ecpu_freq_keys,
                          sizeof(k_ecpu_freq_keys) / sizeof(k_ecpu_freq_keys[0]),
                          hb_ir_state.ecpu_freqs, &hb_ir_state.ecpu_freq_count);
          parse_freq_keys(properties, k_pcpu_freq_keys,
                          sizeof(k_pcpu_freq_keys) / sizeof(k_pcpu_freq_keys[0]),
                          hb_ir_state.pcpu_freqs, &hb_ir_state.pcpu_freq_count);
          parse_freq_keys(properties, k_scpu_freq_keys,
                          sizeof(k_scpu_freq_keys) / sizeof(k_scpu_freq_keys[0]),
                          hb_ir_state.scpu_freqs, &hb_ir_state.scpu_freq_count);
        }
        if (hb_ir_state.gpu_freq_count == 0) {
          parse_freq_keys(properties, k_gpu_freq_keys,
                          sizeof(k_gpu_freq_keys) / sizeof(k_gpu_freq_keys[0]),
                          hb_ir_state.gpu_freqs, &hb_ir_state.gpu_freq_count);
          if (hb_ir_state.gpu_freq_count == 0)
            parse_gpu_freq_fallback(properties);
        }
        CFRelease(properties);
      }
    }
    IOObjectRelease(entry);
    need_cpu = hb_ir_state.ecpu_freq_count == 0 ||
               hb_ir_state.pcpu_freq_count == 0 ||
               (hb_hw.s_cores > 0 && hb_ir_state.scpu_freq_count == 0);
    if (!need_cpu && hb_ir_state.gpu_freq_count > 0) break;
  }
  IOObjectRelease(iterator);
}

// ---- H11ANEIn power-state polling (fallback ANE utilization) ---------------

static int ane_service_is_exclave(io_service_t svc) {
  if (svc == MACH_PORT_NULL) return 0;
  int isExclave = 0;
  CFTypeRef proxy = IORegistryEntryCreateCFProperty(
      svc, CFSTR("IOExclaveProxy"), kCFAllocatorDefault, 0);
  if (proxy != NULL) {
    if (CFGetTypeID(proxy) == CFBooleanGetTypeID()) {
      isExclave = CFBooleanGetValue((CFBooleanRef)proxy) ? 1 : 0;
    }
    CFRelease(proxy);
  }
  if (!isExclave) {
    CFTypeRef nm = IORegistryEntryCreateCFProperty(
        svc, CFSTR("IONameMatched"), kCFAllocatorDefault, 0);
    if (nm != NULL) {
      if (CFGetTypeID(nm) == CFStringGetTypeID() &&
          CFStringFind((CFStringRef)nm, CFSTR("exclave"),
                       kCFCompareCaseInsensitive).location != kCFNotFound) {
        isExclave = 1;
      }
      CFRelease(nm);
    }
  }
  return isExclave;
}

void hb_ir_collect_ane_services(void) {
  for (int i = 0; i < HEMOTOP_MAX_ANE_SERVICES; i++) hb_ir_state.ane_svcs[i] = 0;
  hb_ir_state.ane_svc_count = 0;
  hb_ir_state.ane_exclave = 0;
  io_iterator_t iterator = 0;
  CFMutableDictionaryRef match = IOServiceMatching("H11ANEIn");
  if (match == NULL) return;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iterator) !=
      kIOReturnSuccess) {
    return;
  }
  io_object_t entry;
  while ((entry = IOIteratorNext(iterator)) != 0) {
    if (hb_ir_state.ane_svc_count < HEMOTOP_MAX_ANE_SERVICES) {
      hb_ir_state.ane_svcs[hb_ir_state.ane_svc_count++] = entry;
    } else {
      IOObjectRelease(entry);
    }
  }
  IOObjectRelease(iterator);
  for (int i = 0; i < hb_ir_state.ane_svc_count; i++) {
    if (ane_service_is_exclave(hb_ir_state.ane_svcs[i])) {
      hb_ir_state.ane_exclave = 1;
      break;
    }
  }
}

// 1 if any cluster powered, 0 if all readable idle, -1 if none readable.
int hb_ir_read_any_ane_powered(void) {
  if (hb_ir_state.ane_svc_count <= 0) return -1;
  int anyReadable = 0, anyPowered = 0;
  for (int i = 0; i < hb_ir_state.ane_svc_count; i++) {
    io_service_t svc = hb_ir_state.ane_svcs[i];
    if (svc == MACH_PORT_NULL) continue;
    CFTypeRef pm = IORegistryEntryCreateCFProperty(
        svc, CFSTR("IOPowerManagement"), kCFAllocatorDefault, 0);
    if (pm == NULL) continue;
    int state = -1;
    if (CFGetTypeID(pm) == CFDictionaryGetTypeID()) {
      CFNumberRef cur = (CFNumberRef)CFDictionaryGetValue(
          (CFDictionaryRef)pm, CFSTR("CurrentPowerState"));
      int v = 0;
      if (cur != NULL && CFGetTypeID(cur) == CFNumberGetTypeID() &&
          CFNumberGetValue(cur, kCFNumberIntType, &v)) {
        state = v;
      }
    }
    CFRelease(pm);
    if (state < 0) continue;
    anyReadable = 1;
    if (state >= 1) anyPowered = 1;
  }
  if (!anyReadable) return -1;
  return anyPowered ? 1 : 0;
}

// ---- IOReport init / cleanup ------------------------------------------------

static int ir_resolve_api(void) {
  hb_ir_state.dl = dlopen("/usr/lib/libIOReport.dylib", RTLD_NOW | RTLD_GLOBAL);
  if (hb_ir_state.dl == NULL) return -1;
  memset(&hb_ir_api, 0, sizeof(hb_ir_api));
  hb_ir_api.CopyGroup = (ir_copy_group_fn)dlsym(hb_ir_state.dl, "IOReportCopyChannelsInGroup");
  hb_ir_api.Merge = (ir_merge_fn)dlsym(hb_ir_state.dl, "IOReportMergeChannels");
  hb_ir_api.CreateSubscription =
      (ir_create_sub_fn)dlsym(hb_ir_state.dl, "IOReportCreateSubscription");
  hb_ir_api.CreateSamples =
      (ir_create_samples_fn)dlsym(hb_ir_state.dl, "IOReportCreateSamples");
  hb_ir_api.ChannelGetGroup =
      (ir_chan_str_fn)dlsym(hb_ir_state.dl, "IOReportChannelGetGroup");
  hb_ir_api.ChannelGetSubGroup =
      (ir_chan_str_fn)dlsym(hb_ir_state.dl, "IOReportChannelGetSubGroup");
  hb_ir_api.ChannelGetChannelName =
      (ir_chan_str_fn)dlsym(hb_ir_state.dl, "IOReportChannelGetChannelName");
  hb_ir_api.ChannelGetUnitLabel =
      (ir_chan_str_fn)dlsym(hb_ir_state.dl, "IOReportChannelGetUnitLabel");
  hb_ir_api.StateGetCount = (ir_state_count_fn)dlsym(hb_ir_state.dl, "IOReportStateGetCount");
  hb_ir_api.StateGetNameForIndex =
      (ir_state_name_fn)dlsym(hb_ir_state.dl, "IOReportStateGetNameForIndex");
  hb_ir_api.StateGetResidency =
      (ir_state_res_fn)dlsym(hb_ir_state.dl, "IOReportStateGetResidency");
  hb_ir_api.SimpleGetIntegerValue =
      (ir_simple_get_fn)dlsym(hb_ir_state.dl, "IOReportSimpleGetIntegerValue");
  if (!hb_ir_api.CopyGroup || !hb_ir_api.Merge || !hb_ir_api.CreateSubscription ||
      !hb_ir_api.CreateSamples || !hb_ir_api.ChannelGetGroup ||
      !hb_ir_api.ChannelGetSubGroup || !hb_ir_api.ChannelGetChannelName ||
      !hb_ir_api.ChannelGetUnitLabel || !hb_ir_api.StateGetCount ||
      !hb_ir_api.StateGetNameForIndex || !hb_ir_api.StateGetResidency ||
      !hb_ir_api.SimpleGetIntegerValue) {
    dlclose(hb_ir_state.dl);
    hb_ir_state.dl = NULL;
    memset(&hb_ir_api, 0, sizeof(hb_ir_api));
    return -1;
  }
  return 0;
}

int hb_ir_ensure(void) {
  if (hb_ir_state.ready) return 0;
  if (hb_ir_state.failed) return -1;

  if (hb_ir_state.dl == NULL) {
    if (ir_resolve_api() != 0) {
      hb_ir_state.failed = 1;
      return -1;
    }
  }
  if (hb_tb.denom == 0) mach_timebase_info(&hb_tb);

  CFDictionaryRef raw = hb_ir_copy_all_raw();
  if (raw == NULL) {
    hb_ir_state.failed = 1;
    return -1;
  }
  CFMutableDictionaryRef mainBase =
      (CFMutableDictionaryRef)hb_ir_filter_main_channels(raw);
  if (mainBase == NULL) {
    CFRelease(raw);
    hb_ir_state.failed = 1;
    return -1;
  }

  // Try subscribing with the synthetic AppleCLPC energy channels (CPU Energy +
  // ANE only) first; if the OS refuses them, fall back to the plain set.
  CFMutableDictionaryRef withClpc = hb_ir_copy_with_clpc(mainBase);
  CFMutableDictionaryRef mainChosen = NULL;
  CFMutableDictionaryRef mainSubbed = NULL;
  hemotop_ir_sub_t mainSub = NULL;
  int clpcSubOk = 0;
  if (withClpc != NULL) {
    CFMutableDictionaryRef subsystem = NULL;
    hemotop_ir_sub_t sub =
        hb_ir_api.CreateSubscription(NULL, withClpc, &subsystem, 0, NULL);
    if (sub != NULL) {
      mainSub = sub;
      mainSubbed = subsystem;
      mainChosen = withClpc;
      clpcSubOk = 1;
    } else {
      if (subsystem != NULL) CFRelease(subsystem);
      CFRelease(withClpc);
    }
  }
  if (mainSub == NULL) {
    CFMutableDictionaryRef subsystem = NULL;
    hemotop_ir_sub_t sub =
        hb_ir_api.CreateSubscription(NULL, mainBase, &subsystem, 0, NULL);
    if (sub != NULL) {
      mainSub = sub;
      mainSubbed = subsystem;
      mainChosen = mainBase;
    } else {
      if (subsystem != NULL) CFRelease(subsystem);
      CFRelease(mainBase);
    }
  }
  if (mainChosen != NULL && mainChosen != mainBase) CFRelease(mainBase);
  if (mainSub == NULL) {
    CFRelease(raw);
    hb_ir_state.failed = 1;
    return -1;
  }
  hb_ir_state.main.sub = mainSub;
  hb_ir_state.main.channels = mainChosen;
  hb_ir_state.main.subbed = mainSubbed;
  hb_ir_state.main.is_pmp = 0;
  hb_ir_state.main.entries = NULL;
  hb_ir_state.main.count = 0;
  hb_ir_state.main.have_prev = 0;
  hb_ir_state.main.prev_time = 0;
  hb_ir_state.main.key_count = 0;

  // Separate PMP subscription (heavy provider; sampled every 2nd tick).
  // Only include PMP "Energy" CPU histograms when CLPC CPU Energy is absent.
  int pmpHasAneUtil = 0;
  CFMutableDictionaryRef pmpDict = (CFMutableDictionaryRef)hb_ir_filter_pmp_channels(
      raw, clpcSubOk ? 0 : 1, &pmpHasAneUtil);
  if (pmpDict != NULL) {
    CFMutableDictionaryRef subsystem = NULL;
    hemotop_ir_sub_t sub =
        hb_ir_api.CreateSubscription(NULL, pmpDict, &subsystem, 0, NULL);
    if (sub != NULL) {
      hb_ir_state.pmp.sub = sub;
      hb_ir_state.pmp.channels = pmpDict;
      hb_ir_state.pmp.subbed = subsystem;
      hb_ir_state.pmp.is_pmp = 1;
      hb_ir_state.pmp.entries = NULL;
      hb_ir_state.pmp.count = 0;
      hb_ir_state.pmp.have_prev = 0;
      hb_ir_state.pmp.prev_time = 0;
      hb_ir_state.pmp.key_count = 0;
      hb_ir_state.pmp_ready = 1;
    } else {
      if (subsystem != NULL) CFRelease(subsystem);
      CFRelease(pmpDict);
    }
  }
  CFRelease(raw);

  load_frequency_tables();

  // If the PMP subscription carries ANE floor/engine util channels, H11ANEIn
  // power polling is skipped entirely.
  hb_ir_state.has_ane_util = (hb_ir_state.pmp_ready && pmpHasAneUtil) ? 1 : 0;
  hb_ir_state.ready = 1;
  return 0;
}

static int ir_lookup_state_freq(uint8_t role, int vIdx) {
  switch (role) {
    case IR_ROLE_CPU_E_COMPLEX:
    case IR_ROLE_CPU_E_CORES:
      return vIdx < hb_ir_state.ecpu_freq_count ? (int)hb_ir_state.ecpu_freqs[vIdx] : 0;
    case IR_ROLE_CPU_M_CORES:
      if (vIdx < hb_ir_state.scpu_freq_count) return (int)hb_ir_state.scpu_freqs[vIdx];
      if (vIdx < hb_ir_state.pcpu_freq_count) return (int)hb_ir_state.pcpu_freqs[vIdx];
      return 0;
    case IR_ROLE_CPU_S_COMPLEX:
      return vIdx < hb_ir_state.scpu_freq_count ? (int)hb_ir_state.scpu_freqs[vIdx] : 0;
    case IR_ROLE_CPU_S_CORES:
      // PACC0_PCPU* (Super-tier cores) use the P-cluster voltage-state table in
      // the reference implementation.
      return vIdx < hb_ir_state.pcpu_freq_count ? (int)hb_ir_state.pcpu_freqs[vIdx] : 0;
    case IR_ROLE_CPU_P_COMPLEX:
    case IR_ROLE_CPU_P_CORES:
      return vIdx < hb_ir_state.pcpu_freq_count ? (int)hb_ir_state.pcpu_freqs[vIdx] : 0;
    default:
      return 0;
  }
}

static void ir_free_table(ir_stream_t *st) {
  free(st->entries);
  st->entries = NULL;
  st->count = 0;
  st->key_count = 0;
}

// Builds the flat channel table from a real sample dictionary (state names are
// only exposed on sample items). Runs once per subscription lifetime.
int hb_ir_table_build(ir_stream_t *st, CFDictionaryRef sample) {
  if (sample == NULL) return 0;
  CFArrayRef arr =
      (CFArrayRef)CFDictionaryGetValue(sample, CFSTR("IOReportChannels"));
  if (arr == NULL) return 0;
  int count = (int)CFArrayGetCount(arr);
  ir_free_table(st);
  if (count <= 0) return 0;
  st->entries = (ir_ch_entry_t *)calloc((size_t)count, sizeof(ir_ch_entry_t));
  if (st->entries == NULL) return 0;
  st->count = count;
  for (int i = 0; i < count; i++) {
    CFDictionaryRef item = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, i);
    ir_ch_entry_t *e = &st->entries[i];
    e->key_slot = 0xFFFF;
    if (item == NULL) continue;
    char grp[64], sub[96], chn[256];
    grp[0] = '\0';
    sub[0] = '\0';
    chn[0] = '\0';
    hb_cf_to_cstr(hb_ir_api.ChannelGetGroup(item), grp, sizeof(grp));
    if (grp[0] == '\0') continue;
    hb_cf_to_cstr(hb_ir_api.ChannelGetSubGroup(item), sub, sizeof(sub));
    hb_cf_to_cstr(hb_ir_api.ChannelGetChannelName(item), chn, sizeof(chn));
    uint8_t dir = 0;
    int role = st->is_pmp
                   ? hb_ir_classify_pmp_role(grp, sub, chn, 1, &dir)
                   : hb_ir_classify_main_role(grp, sub, chn, &dir);
    if (role == IR_ROLE_SKIP) continue;
    e->role = (uint8_t)role;
    e->dir = dir;
    int is_simple = 0;
    switch (role) {
      case IR_ROLE_CLPC_CPU:
      case IR_ROLE_CLPC_ANE:
      case IR_ROLE_AMC_EXACT:
      case IR_ROLE_AMC_TOTAL:
      case IR_ROLE_AMC_PRIM:
      case IR_ROLE_AMC_PART:
      case IR_ROLE_AMC_CLIENT:
      case IR_ROLE_AMC_ANE:
      case IR_ROLE_PMP_DRAM_BW:
        is_simple = 1;
        break;
      case IR_ROLE_EM_CPU_TOTAL:
      case IR_ROLE_EM_CPU_TYPED:
      case IR_ROLE_EM_GPU_NAMED:
      case IR_ROLE_EM_GPU_ALIAS:
      case IR_ROLE_EM_GPU_SRAM:
      case IR_ROLE_EM_ANE_NAMED:
      case IR_ROLE_EM_ANE_BLOCK:
      case IR_ROLE_EM_DRAM_NAMED:
      case IR_ROLE_EM_DRAM_BLOCK:
        is_simple = 1;
        e->unit_scale = hb_ir_energy_unit_scale(hb_ir_api.ChannelGetUnitLabel(item));
        break;
      default:
        break;
    }
    if (is_simple) {
      e->is_simple = 1;
      continue;
    }
    int32_t n = hb_ir_api.StateGetCount(item);
    if (n <= 0) {
      e->role = IR_ROLE_SKIP;
      continue;
    }
    if (n > IR_MAX_STATES) n = IR_MAX_STATES;
    if ((role == IR_ROLE_PMP_AMCC_DCS_BW || role == IR_ROLE_PMP_ANE_AF_BW ||
         role == IR_ROLE_PMP_ANE_UTIL || role == IR_ROLE_PMP_CPU_POWER) &&
        n <= 1) {
      e->role = IR_ROLE_SKIP;
      continue;
    }
    e->state_count = (uint8_t)n;
    char names[IR_MAX_STATES][48];
    for (int32_t s = 0; s < n; s++) {
      names[s][0] = '\0';
      hb_cf_to_cstr(hb_ir_api.StateGetNameForIndex(item, s), names[s], sizeof(names[s]));
    }
    if (role == IR_ROLE_GPU_GPUPH) {
      int activeIdx = 0;
      for (int32_t s = 0; s < n; s++) {
        int active = strcmp(names[s], "OFF") != 0 &&
                     strcmp(names[s], "IDLE") != 0 &&
                     strcmp(names[s], "DOWN") != 0;
        if (!active) continue;
        e->active_mask |= (1ULL << s);
        if (activeIdx < hb_ir_state.gpu_freq_count)
          e->state_val[s] = (double)hb_ir_state.gpu_freqs[activeIdx];
        activeIdx++;
      }
    } else if (role >= IR_ROLE_CPU_E_COMPLEX && role <= IR_ROLE_CPU_S_CORES) {
      for (int32_t s = 0; s < n; s++) {
        if (strcmp(names[s], "OFF") == 0 || strcmp(names[s], "IDLE") == 0 ||
            strcmp(names[s], "DOWN") == 0 || strcmp(names[s], "SLEEP") == 0)
          continue;
        e->active_mask |= (1ULL << s);
        int freq = 0;
        if (names[s][0] == 'V') {
          int vIdx = -1;
          if (sscanf(names[s], "V%d", &vIdx) == 1 && vIdx >= 0)
            freq = ir_lookup_state_freq((uint8_t)role, vIdx);
        }
        if (freq == 0) {
          for (int c = 0; names[s][c]; c++) {
            if (names[s][c] >= '0' && names[s][c] <= '9') {
              freq = atoi(&names[s][c]);
              break;
            }
          }
        }
        e->state_val[s] = (double)freq;
      }
    } else if (role == IR_ROLE_PMP_AMCC_DCS_BW) {
      for (int32_t s = 0; s < n; s++) {
        double val = 0.0;
        int valid = 0;
        if (s == 0) {
          valid = 1;
        } else {
          val = atof(names[s]);
          valid = val > 0.0;
        }
        e->state_val[s] = val;
        if (valid) e->active_mask |= (1ULL << s);
      }
    } else if (role == IR_ROLE_PMP_ANE_AF_BW) {
      for (int32_t s = 0; s < n; s++) {
        e->state_val[s] = s == 0 ? 0.0 : atof(names[s]);
        e->active_mask |= (1ULL << s);
      }
    } else if (role == IR_ROLE_PMP_ANE_UTIL) {
      for (int32_t s = 0; s < n; s++) {
        int active = strcmp(names[s], "OFF") != 0 &&
                     strcmp(names[s], "IDLE") != 0 &&
                     strcmp(names[s], "DOWN") != 0 &&
                     strcmp(names[s], "SLEEP") != 0 &&
                     strcmp(names[s], "VMIN") != 0 &&
                     strcmp(names[s], "F1") != 0 &&
                     strcmp(names[s], "F2") != 0 &&
                     strcmp(names[s], "0%") != 0;
        if (active) e->active_mask |= (1ULL << s);
      }
    } else if (role == IR_ROLE_PMP_CPU_POWER) {
      double bins[IR_MAX_STATES];
      for (int32_t s = 0; s < n; s++) bins[s] = atof(names[s]);
      e->state_val[0] = 0.0;
      for (int32_t s = 1; s < n; s++) {
        e->state_val[s] = (bins[s - 1] + bins[s]) / 2.0;
        e->active_mask |= (1ULL << s);
      }
    }
    if (role == IR_ROLE_PMP_AMCC_DCS_BW) {
      e->key_slot = hb_ir_key_slot(st, grp, chn, 0, dir);
    } else if (role == IR_ROLE_PMP_ANE_AF_BW) {
      e->key_slot = hb_ir_key_slot(st, grp, chn, 1, dir);
    } else if (role == IR_ROLE_PMP_CPU_POWER) {
      e->key_slot = hb_ir_key_slot(st, grp, chn, 2, 0);
    } else if (role == IR_ROLE_PMP_ANE_UTIL) {
      hb_ir_state.has_ane_util = 1;
    }
  }
  return 1;
}

void hb_ir_table_store_raw(ir_stream_t *st, CFDictionaryRef sample) {
  if (st->entries == NULL || sample == NULL) return;
  CFArrayRef arr =
      (CFArrayRef)CFDictionaryGetValue(sample, CFSTR("IOReportChannels"));
  if (arr == NULL || CFArrayGetCount(arr) < st->count) return;
  for (int i = 0; i < st->count; i++) {
    ir_ch_entry_t *e = &st->entries[i];
    if (e->role == IR_ROLE_SKIP) continue;
    CFDictionaryRef item = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, i);
    if (item == NULL) continue;
    if (e->is_simple) {
      int64_t v = hb_ir_api.SimpleGetIntegerValue(item, 0);
      e->prev_simple = v > 0 ? (uint64_t)v : 0;
    } else {
      for (int s = 0; s < e->state_count; s++) {
        int64_t r = hb_ir_api.StateGetResidency(item, s);
        e->prev_res[s] = r > 0 ? (uint64_t)r : 0;
      }
    }
  }
}

static void ir_stream_cleanup(ir_stream_t *st) {
  if (st->sub != NULL) {
    CFRelease(st->sub);
    st->sub = NULL;
  }
  if (st->channels != NULL) {
    CFRelease(st->channels);
    st->channels = NULL;
  }
  if (st->subbed != NULL) {
    CFRelease(st->subbed);
    st->subbed = NULL;
  }
  ir_free_table(st);
  st->have_prev = 0;
  st->prev_time = 0;
}

void hb_ir_cleanup_state(void) {
  ir_stream_cleanup(&hb_ir_state.main);
  ir_stream_cleanup(&hb_ir_state.pmp);
  for (int i = 0; i < HEMOTOP_MAX_ANE_SERVICES; i++) {
    if (hb_ir_state.ane_svcs[i] != 0) IOObjectRelease(hb_ir_state.ane_svcs[i]);
  }
  if (hb_ir_state.dl != NULL) dlclose(hb_ir_state.dl);
  memset(&hb_ir_api, 0, sizeof(hb_ir_api));
  memset(&hb_ir_state, 0, sizeof(hb_ir_state));
  hb_ir_state.ane_svc_count = -1;
}
