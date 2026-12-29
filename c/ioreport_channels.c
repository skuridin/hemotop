// ioreport_channels.c - IOReport channel classification/filtering, targeted
// per-group channel discovery, AppleCLPC synthetic energy channels, and pmgr
// frequency-table parsing. Strictly read-only; single-threaded.

#include "bridge_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static void ir_merge(CFMutableDictionaryRef dst, CFDictionaryRef src) {
  if (dst == NULL || src == NULL || hb_ir_api.Merge == NULL) return;
  hb_ir_api.Merge((CFDictionaryRef)dst, src, NULL);
}

static int is_exact_aggregate_dcs(const char *chn) {
  return strcmp(chn, "DCS") == 0 || strcmp(chn, "DCS RD") == 0 ||
         strcmp(chn, "DCS WR") == 0;
}
static int is_total_dcs(const char *chn) {
  return strcmp(chn, "TOTAL DCS") == 0 || strcmp(chn, "TOTAL DCS RD") == 0 ||
         strcmp(chn, "TOTAL DCS WR") == 0;
}
static int is_prim_aggregate_dcs(const char *chn) {
  return strcmp(chn, "PRIM DCS") == 0 || strcmp(chn, "PRIM DCS RD") == 0 ||
         strcmp(chn, "PRIM DCS WR") == 0;
}
static int is_partition_dcs(const char *chn) {
  if (strncmp(chn, "DCS_", 4) == 0) return 1;
  if (strncmp(chn, "DCS", 3) == 0 && chn[3] >= '0' && chn[3] <= '9') return 1;
  return 0;
}
static int is_client_dcs(const char *chn) {
  return !is_exact_aggregate_dcs(chn) && !is_total_dcs(chn) &&
         !is_prim_aggregate_dcs(chn) && !is_partition_dcs(chn) &&
         strstr(chn, " DCS ") != NULL;
}

static int str_has_token(const char *str, const char *token) {
  size_t tokenLen = strlen(token);
  if (tokenLen == 0) return 0;
  const char *p = str;
  while ((p = strstr(p, token)) != NULL) {
    char before = (p == str) ? '\0' : p[-1];
    char after = p[tokenLen];
    int beforeOK = (before == '\0' || before == ' ' || before == '-' ||
                    before == '_' || before == '(' || before == '/');
    int afterOK = (after == '\0' || after == ' ' || after == '-' ||
                   after == '_' || after == ')' || after == '/' ||
                   after == '+');
    if (beforeOK && afterOK) return 1;
    p += tokenLen;
  }
  return 0;
}

static int amc_channel_direction(const char *chn) {
  if (chn == NULL) return 0;
  if (strstr(chn, "RD+WR") != NULL || str_has_token(chn, "RW")) return 0;
  if (str_has_token(chn, "RD")) return 1;
  if (str_has_token(chn, "WR")) return 2;
  return 0;
}

static int is_acc_cluster_channel(const char *chn, const char *prefix) {
  size_t len = strlen(prefix);
  if (strncmp(chn, prefix, len) != 0) return 0;
  const char *p = chn + len;
  while (*p >= '0' && *p <= '9') p++;
  return *p == '\0';
}

static int is_pmp_group(const char *grp) {
  if (strncmp(grp, "PMP", 3) != 0) return 0;
  for (const char *p = grp + 3; *p; p++) {
    if (*p < '0' || *p > '9') return 0;
  }
  return 1;
}

static int is_ane_channel_name(const char *chn) {
  return strstr(chn, "ANE") != NULL || strstr(chn, "ane") != NULL;
}

// ANE performance-floor request channels: "ANE-AF-BW", "ANE-DCS-BW",
// "ANE-LNK0-AF-BW", "ANE0-AF-BW", ...
static int is_ane_floor_channel_name(const char *chn, const char *sub) {
  if (strstr(sub, "Floor") == NULL) return 0;
  if (strncmp(chn, "ANE", 3) != 0) return 0;
  const char *p = chn + 3;
  while (*p >= '0' && *p <= '9') p++;
  if (strncmp(p, "-LNK", 4) == 0) {
    p += 4;
    while (*p >= '0' && *p <= '9') p++;
  }
  return strcmp(p, "-AF-BW") == 0 || strcmp(p, "-DCS-BW") == 0;
}

static int is_ane_engine_state_channel_name(const char *chn,
                                             const char *sub) {
  if (strncmp(chn, "ANE", 3) != 0) return 0;
  const char *p = chn + 3;
  while (*p >= '0' && *p <= '9') p++;
  if (*p != '\0') return 0;
  return strstr(sub, "Floor") != NULL || strstr(sub, "Fast-Die") != NULL ||
         strstr(sub, "CE") != NULL || strstr(sub, "SOC") != NULL ||
         strstr(sub, "Util") != NULL;
}

enum { HEMOTOP_ANE_BW_READ = 0, HEMOTOP_ANE_BW_WRITE = 1, HEMOTOP_ANE_BW_COMBINED = 2 };

static int ane_bw_kind(const char *chn) {
  if (strstr(chn, "RD+WR") != NULL || strstr(chn, "RW") != NULL)
    return HEMOTOP_ANE_BW_COMBINED;
  if (strstr(chn, "RD") != NULL) return HEMOTOP_ANE_BW_READ;
  return HEMOTOP_ANE_BW_WRITE;
}

static int is_ane_bw_direction_channel(const char *chn) {
  return strstr(chn, "RD+WR") != NULL || strstr(chn, "RW") != NULL ||
         strstr(chn, "RD") != NULL || strstr(chn, "WR") != NULL;
}

// CPU cluster power histograms in PMP / "Energy": "PACC", "PACC0",
// "EACC0 SRAM"... Not "AGX" (GPU).
static int is_pmp_cpu_power_channel(const char *sub, const char *chn) {
  if (strcmp(sub, "Energy") != 0 || strlen(chn) < 4) return 0;
  if (strncmp(chn + 1, "ACC", 3) != 0) return 0;
  const char *p = chn + 4;
  while (*p >= '0' && *p <= '9') p++;
  return *p == '\0' || strcmp(p, " SRAM") == 0;
}

enum { HEMOTOP_AMCC_BW_READ = 1, HEMOTOP_AMCC_BW_WRITE = 2, HEMOTOP_AMCC_BW_COMBINED = 3 };

static int amcc_dcs_bw_direction(const char *chn) {
  if (strncmp(chn, "AMCC", 4) != 0) return 0;
  const char *p = chn + 4;
  while (*p >= '0' && *p <= '9') p++;
  if (*p != ' ') return 0;
  p++;
  if (strcmp(p, "RD+WR") == 0) return HEMOTOP_AMCC_BW_COMBINED;
  if (strcmp(p, "RD") == 0) return HEMOTOP_AMCC_BW_READ;
  if (strcmp(p, "WR") == 0) return HEMOTOP_AMCC_BW_WRITE;
  return 0;
}

static int is_amcc_dcs_bw_channel(const char *sub, const char *chn) {
  return strcmp(sub, "DCS BW") == 0 && amcc_dcs_bw_direction(chn) != 0;
}

double hb_ir_energy_unit_scale(CFStringRef unitRef) {
  if (unitRef == NULL) return 1e-6;
  char unit[32];
  unit[0] = '\0';
  hb_cf_to_cstr(unitRef, unit, sizeof(unit));
  for (int i = 0; unit[i]; i++) {
    if (unit[i] == ' ') {
      unit[i] = '\0';
      break;
    }
  }
  if (strcmp(unit, "mJ") == 0) return 1e-3;
  if (strcmp(unit, "uJ") == 0) return 1e-6;
  if (strcmp(unit, "nJ") == 0) return 1e-9;
  return 1e-6;
}

uint16_t hb_ir_key_slot(ir_stream_t *st, const char *grp, const char *chn,
                            uint8_t family, uint8_t kind) {
  for (int i = 0; i < st->key_count; i++) {
    if (st->keys[i].family == family && st->keys[i].kind == kind &&
        strcmp(st->keys[i].grp, grp) == 0 && strcmp(st->keys[i].chn, chn) == 0)
      return (uint16_t)i;
  }
  if (st->key_count >= IR_MAX_KEYED) return 0xFFFF;
  int idx = st->key_count++;
  snprintf(st->keys[idx].grp, sizeof(st->keys[idx].grp), "%s", grp);
  snprintf(st->keys[idx].chn, sizeof(st->keys[idx].chn), "%s", chn);
  st->keys[idx].family = family;
  st->keys[idx].kind = kind;
  return (uint16_t)idx;
}



static int ir_cpu_role(const char *chn) {
  int isM = (strstr(chn, "MCPU") != NULL) || is_acc_cluster_channel(chn, "MACC");
  int isS = (strstr(chn, "SCPU") != NULL) || is_acc_cluster_channel(chn, "SACC");
  int isE = (strstr(chn, "ECPU") != NULL) || is_acc_cluster_channel(chn, "EACC") ||
            (!isM && strcmp(chn, "CPU0") == 0);
  int isP = (strstr(chn, "PCPU") != NULL) || is_acc_cluster_channel(chn, "PACC") ||
            (!isM && strcmp(chn, "CPU1") == 0);
  if (isM) return IR_ROLE_CPU_M_CORES;
  if (isE && strstr(chn, "ECPU") != NULL) return IR_ROLE_CPU_E_CORES;
  if (isE) return IR_ROLE_CPU_E_COMPLEX;
  if (isP && strstr(chn, "PCPU") != NULL)
    return (hb_hw.s_cores > 0) ? IR_ROLE_CPU_S_CORES : IR_ROLE_CPU_P_CORES;
  if (isP) return IR_ROLE_CPU_P_COMPLEX;
  if (isS) return IR_ROLE_CPU_S_COMPLEX;
  return IR_ROLE_SKIP;
}

// Classifies one non-PMP channel (CLPC, GPU Stats, CPU Stats, Energy Model /
// Energy Counters, AMC Stats) into its fixed role. `dir_out` receives the AMC
// direction when applicable.
int hb_ir_classify_main_role(const char *grp, const char *sub,
                                 const char *chn, uint8_t *dir_out) {
  if (dir_out != NULL) *dir_out = 0;
  if (strcmp(grp, "CLPC") == 0) {
    if (strcmp(chn, "CPU Energy") == 0) return IR_ROLE_CLPC_CPU;
    if (strcmp(chn, "ANE") == 0) return IR_ROLE_CLPC_ANE;
    return IR_ROLE_SKIP;
  }
  if (strcmp(grp, "GPU Stats") == 0) {
    if (strcmp(sub, "GPU Performance States") == 0 && strcmp(chn, "GPUPH") == 0)
      return IR_ROLE_GPU_GPUPH;
    return IR_ROLE_SKIP;
  }
  if (strcmp(grp, "CPU Stats") == 0) {
    if (strcmp(sub, "CPU Complex Performance States") != 0 &&
        strcmp(sub, "CPU Core Performance States") != 0)
      return IR_ROLE_SKIP;
    return ir_cpu_role(chn);
  }
  if (strcmp(grp, "Energy Model") == 0 || strcmp(grp, "Energy Counters") == 0) {
    int isTypedCpuEnergy =
        strstr(chn, "ECPU Energy") != NULL || strstr(chn, "PCPU Energy") != NULL ||
        strstr(chn, "MCPU Energy") != NULL || strstr(chn, "eCPUs Energy") != NULL ||
        strstr(chn, "pCPUs Energy") != NULL || strstr(chn, "mCPUs Energy") != NULL;
    if (isTypedCpuEnergy) return IR_ROLE_EM_CPU_TYPED;
    if (strstr(chn, "CPU Energy") != NULL || strstr(chn, "CPUs Energy") != NULL)
      return IR_ROLE_EM_CPU_TOTAL;
    if (strcmp(chn, "GPU Energy") == 0) return IR_ROLE_EM_GPU_NAMED;
    if (strcmp(chn, "GPU") == 0) return IR_ROLE_EM_GPU_ALIAS;
    if (strncmp(chn, "GPU SRAM", 8) == 0) return IR_ROLE_EM_GPU_SRAM;
    if (strstr(chn, "ANE") != NULL || strstr(chn, "NPU") != NULL ||
        strstr(chn, "Neural") != NULL || strstr(chn, "ane") != NULL) {
      if (strstr(chn, "Energy") != NULL) return IR_ROLE_EM_ANE_NAMED;
      return IR_ROLE_EM_ANE_BLOCK;
    }
    if (strncmp(chn, "DRAM", 4) == 0) {
      if (strstr(chn, "Energy") != NULL) return IR_ROLE_EM_DRAM_NAMED;
      return IR_ROLE_EM_DRAM_BLOCK;
    }
    return IR_ROLE_SKIP;
  }
  if (strcmp(grp, "AMC Stats") == 0) {
    int direction = amc_channel_direction(chn);
    if (dir_out != NULL) *dir_out = (uint8_t)direction;
    if (strncmp(chn, "ANE", 3) == 0 && strstr(chn, "DCS") == NULL)
      return IR_ROLE_AMC_ANE;
    if (is_exact_aggregate_dcs(chn)) return IR_ROLE_AMC_EXACT;
    if (is_total_dcs(chn)) return IR_ROLE_AMC_TOTAL;
    if (is_prim_aggregate_dcs(chn)) return IR_ROLE_AMC_PRIM;
    if (is_partition_dcs(chn)) return IR_ROLE_AMC_PART;
    if (is_client_dcs(chn)) return IR_ROLE_AMC_CLIENT;
    return IR_ROLE_SKIP;
  }
  return IR_ROLE_SKIP;
}

// Classifies one PMP channel (group PMP/PMP0..). `include_energy` enables the
// PMP "Energy" CPU histograms (only subscribed when CLPC CPU Energy is absent).
int hb_ir_classify_pmp_role(const char *grp, const char *sub,
                                const char *chn, int include_energy,
                                uint8_t *dir_out) {
  if (dir_out != NULL) *dir_out = 0;
  if (!is_pmp_group(grp)) return IR_ROLE_SKIP;
  if (include_energy && is_pmp_cpu_power_channel(sub, chn)) {
    if (dir_out != NULL) *dir_out = 0;
    return IR_ROLE_PMP_CPU_POWER;
  }
  if (is_amcc_dcs_bw_channel(sub, chn)) {
    int d = amcc_dcs_bw_direction(chn);
    if (d != 0) {
      if (dir_out != NULL) *dir_out = (uint8_t)d;
      return IR_ROLE_PMP_AMCC_DCS_BW;
    }
  }
  if (strcmp(sub, "DRAM BW") == 0) {
    int d = 0;
    if (strstr(chn, "RD+WR") != NULL || strstr(chn, "RW") != NULL) d = 3;
    else d = amc_channel_direction(chn);
    if (d >= 1 && d <= 3) {
      if (dir_out != NULL) *dir_out = (uint8_t)d;
      return IR_ROLE_PMP_DRAM_BW;
    }
    return IR_ROLE_SKIP;
  }
  if (!is_ane_channel_name(chn)) return IR_ROLE_SKIP;
  if (strcmp(sub, "AF BW") == 0 && is_ane_bw_direction_channel(chn)) {
    if (dir_out != NULL) *dir_out = (uint8_t)ane_bw_kind(chn);
    return IR_ROLE_PMP_ANE_AF_BW;
  }
  if (is_ane_floor_channel_name(chn, sub) ||
      is_ane_engine_state_channel_name(chn, sub)) {
    return IR_ROLE_PMP_ANE_UTIL;
  }
  return IR_ROLE_SKIP;
}

static CFIndex ir_chan_array_count(CFDictionaryRef chans) {
  if (chans == NULL) return 0;
  CFArrayRef arr =
      (CFArrayRef)CFDictionaryGetValue(chans, CFSTR("IOReportChannels"));
  return arr ? CFArrayGetCount(arr) : 0;
}

static CFDictionaryRef ir_dict_from_kept(CFMutableArrayRef kept) {
  CFMutableDictionaryRef out = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  if (out == NULL) return NULL;
  CFDictionarySetValue(out, CFSTR("IOReportChannels"), kept);
  return out;
}

// Main subscription channel filter: CPU Stats (preferred EACC complex +
// PACC0_MCPU* + PACC0_PCPU*, fallback PACC0/SACC/ECPU cores), GPU GPUPH,
// Energy Model / Energy Counters (pruned to live rails), AMC Stats.
// Classifies every channel once into a compact role array, then keeps the
// preferred CPU cluster families plus every matched GPU/Energy/AMC channel.
CFDictionaryRef hb_ir_filter_main_channels(CFDictionaryRef raw) {
  if (raw == NULL) return NULL;
  CFArrayRef arr =
      (CFArrayRef)CFDictionaryGetValue(raw, CFSTR("IOReportChannels"));
  CFIndex n = arr ? CFArrayGetCount(arr) : 0;
  if (n == 0) return NULL;

  uint8_t *roles = (uint8_t *)calloc((size_t)n, sizeof(uint8_t));
  if (roles == NULL) return NULL;

  int hasEComplex = 0, hasECores = 0, hasMCores = 0, hasSCores = 0;
  int hasPComplex = 0, hasPCores = 0, hasSComplex = 0;
  CFStringRef lastGrp = NULL;
  char grp[64];
  char sub[96];
  char chn[256];
  grp[0] = '\0';
  for (CFIndex i = 0; i < n; i++) {
    CFDictionaryRef ch = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, i);
    if (ch == NULL) continue;
    CFStringRef gr = hb_ir_api.ChannelGetGroup(ch);
    if (gr == NULL) continue;
    if (gr != lastGrp) {
      hb_cf_to_cstr(gr, grp, sizeof(grp));
      lastGrp = gr;
    }
    int isCpu = strcmp(grp, "CPU Stats") == 0;
    int isGpu = strcmp(grp, "GPU Stats") == 0;
    int isEnergy = strcmp(grp, "Energy Model") == 0 ||
                   strcmp(grp, "Energy Counters") == 0;
    int isAmc = strcmp(grp, "AMC Stats") == 0;
    if (!isCpu && !isGpu && !isEnergy && !isAmc) continue;
    sub[0] = '\0';
    chn[0] = '\0';
    if (isCpu || isGpu) {
      hb_cf_to_cstr(hb_ir_api.ChannelGetSubGroup(ch), sub, sizeof(sub));
    }
    hb_cf_to_cstr(hb_ir_api.ChannelGetChannelName(ch), chn, sizeof(chn));
    int role = IR_ROLE_SKIP;
    if (isCpu) {
      if (strcmp(sub, "CPU Complex Performance States") == 0 ||
          strcmp(sub, "CPU Core Performance States") == 0) {
        role = ir_cpu_role(chn);
        switch (role) {
          case IR_ROLE_CPU_E_COMPLEX: hasEComplex = 1; break;
          case IR_ROLE_CPU_E_CORES: hasECores = 1; break;
          case IR_ROLE_CPU_M_CORES: hasMCores = 1; break;
          case IR_ROLE_CPU_S_CORES: hasSCores = 1; break;
          case IR_ROLE_CPU_P_COMPLEX: hasPComplex = 1; break;
          case IR_ROLE_CPU_P_CORES: hasPCores = 1; break;
          case IR_ROLE_CPU_S_COMPLEX: hasSComplex = 1; break;
          default: break;
        }
      }
    } else if (isGpu) {
      if (strcmp(sub, "GPU Performance States") == 0 &&
          strcmp(chn, "GPUPH") == 0)
        role = IR_ROLE_GPU_GPUPH;
    } else {
      role = hb_ir_classify_main_role(grp, "", chn, NULL);
    }
    roles[i] = (uint8_t)role;
  }

  CFMutableArrayRef kept =
      CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
  if (kept == NULL) {
    free(roles);
    return NULL;
  }
  for (CFIndex i = 0; i < n; i++) {
    int keep = 0;
    switch (roles[i]) {
      case IR_ROLE_CPU_E_COMPLEX: keep = hasEComplex; break;
      case IR_ROLE_CPU_E_CORES: keep = (!hasEComplex && hasECores); break;
      case IR_ROLE_CPU_M_CORES: keep = hasMCores; break;
      case IR_ROLE_CPU_S_CORES: keep = hasSCores; break;
      case IR_ROLE_CPU_P_COMPLEX: keep = (!hasMCores && !hasSCores); break;
      case IR_ROLE_CPU_P_CORES:
        keep = (!hasMCores && !hasPComplex && hasPCores);
        break;
      case IR_ROLE_CPU_S_COMPLEX:
        keep = (!hasSCores && !hasPComplex && hasSComplex);
        break;
      case IR_ROLE_SKIP: break;
      default: keep = 1; break; // GPU GPUPH, Energy Model/Counters, AMC Stats
    }
    if (keep) {
      CFDictionaryRef ch = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, i);
      if (ch != NULL) CFArrayAppendValue(kept, ch);
    }
  }
  free(roles);
  if (CFArrayGetCount(kept) == 0) {
    CFRelease(kept);
    return NULL;
  }
  CFDictionaryRef out = ir_dict_from_kept(kept);
  CFRelease(kept);
  return out;
}

// PMP subscription channel filter: AMCC DCS BW (3), ANE AF BW (12), ANE
// floor/engine util channels (9), PMP DRAM BW (if present) and - only when
// CLPC is unavailable - the PMP Energy CPU histograms.
CFDictionaryRef hb_ir_filter_pmp_channels(CFDictionaryRef raw,
                                              int include_energy,
                                              int *has_ane_util) {
  if (has_ane_util != NULL) *has_ane_util = 0;
  if (raw == NULL) return NULL;
  CFArrayRef arr =
      (CFArrayRef)CFDictionaryGetValue(raw, CFSTR("IOReportChannels"));
  CFIndex n = arr ? CFArrayGetCount(arr) : 0;
  if (n == 0) return NULL;
  CFMutableArrayRef kept =
      CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
  if (kept == NULL) return NULL;
  CFStringRef lastGrp = NULL;
  char grp[64];
  grp[0] = '\0';
  for (CFIndex i = 0; i < n; i++) {
    CFDictionaryRef ch = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, i);
    if (ch == NULL) continue;
    CFStringRef gr = hb_ir_api.ChannelGetGroup(ch);
    if (gr == NULL) continue;
    if (gr != lastGrp) {
      hb_cf_to_cstr(gr, grp, sizeof(grp));
      lastGrp = gr;
    }
    if (!is_pmp_group(grp)) continue;
    char sub[96];
    char chn[256];
    sub[0] = '\0';
    chn[0] = '\0';
    hb_cf_to_cstr(hb_ir_api.ChannelGetSubGroup(ch), sub, sizeof(sub));
    hb_cf_to_cstr(hb_ir_api.ChannelGetChannelName(ch), chn, sizeof(chn));
    int role = hb_ir_classify_pmp_role(grp, sub, chn, include_energy, NULL);
    if (role == IR_ROLE_SKIP) continue;
    if (role == IR_ROLE_PMP_ANE_UTIL && has_ane_util != NULL) *has_ane_util = 1;
    CFArrayAppendValue(kept, ch);
  }
  if (CFArrayGetCount(kept) == 0) {
    CFRelease(kept);
    return NULL;
  }
  CFDictionaryRef out = ir_dict_from_kept(kept);
  CFRelease(kept);
  return out;
}

// Copies one IOReport group via IOReportCopyChannelsInGroup and merges its
// channels into `*merged`. Returns 1 when the group exists and is non-empty,
// 0 when it is NULL or empty.
static int ir_merge_group(CFMutableDictionaryRef *merged, const char *name) {
  CFStringRef grp =
      CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
  if (grp == NULL) return 0;
  CFDictionaryRef d = hb_ir_api.CopyGroup(grp, NULL, 0, 0, 0);
  CFRelease(grp);
  if (d == NULL) return 0;
  int ok = 0;
  if (ir_chan_array_count(d) > 0) {
    if (*merged == NULL) {
      *merged = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, d);
    } else {
      ir_merge(*merged, d);
    }
    ok = (*merged != NULL);
  }
  CFRelease(d);
  return ok;
}

// Targeted IOReportCopyChannelsInGroup calls across the main groups and the
// PMP/PMP0..7 die groups (stopping at the first NULL/empty die). This avoids
// IOReportCopyAllChannels, which transiently allocates every channel dictionary
// on the system (~7,320 on M6) and permanently bloats the malloc heap (~2.2 MiB).
CFDictionaryRef hb_ir_copy_all_raw(void) {
  CFMutableDictionaryRef merged = NULL;
  const char *groups[] = {"CPU Stats", "GPU Stats", "Energy Model",
                          "Energy Counters", "AMC Stats"};
  for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
    ir_merge_group(&merged, groups[i]);
  }
  for (int die = -1; die < 8; die++) {
    char name[8];
    if (die < 0) snprintf(name, sizeof(name), "PMP");
    else snprintf(name, sizeof(name), "PMP%d", die);
    if (!ir_merge_group(&merged, name) && die >= 0) break;
  }
  return merged;
}

// ---- AppleCLPC synthetic energy channels (macOS 27, M6 = AppleT8152CLPC) ---

typedef struct {
  const char *bundle;
  uint32_t cpu;
  uint32_t ane;
} clpc_driver_keys_t;

static const clpc_driver_keys_t k_clpc_drivers[] = {
    {"com.apple.driver.AppleT6000CLPCv3", 0x47479059, 0x9aaa17f8},
    {"com.apple.driver.AppleT6002CLPC", 0xb501816b, 0x14d5a574},
    {"com.apple.driver.AppleT6020CLPC", 0xe301cd75, 0x7415fb0f},
    {"com.apple.driver.AppleT6022CLPC", 0x76f5fd21, 0x3c097307},
    {"com.apple.driver.AppleT6030CLPC", 0xbe03a01a, 0xb8990c38},
    {"com.apple.driver.AppleT6031CLPC", 0xd81e0084, 0x313a3be1},
    {"com.apple.driver.AppleT6032CLPC", 0xf4a21308, 0x63dc8e25},
    {"com.apple.driver.AppleT6041CLPC", 0x263cf1f0, 0x7849fb5c},
    {"com.apple.driver.AppleT6050CLPC", 0xd3ab60bb, 0x8c0f1c59},
    {"com.apple.driver.AppleT6050dCLPC", 0x18b3010e, 0x188bd883},
    {"com.apple.driver.AppleT8103CLPCv3", 0x2cdd31f2, 0x0667fb81},
    {"com.apple.driver.AppleT8112CLPC", 0xb5435137, 0xea089c36},
    {"com.apple.driver.AppleT8122CLPC", 0x54b51c99, 0x960afe2f},
    {"com.apple.driver.AppleT8132CLPC", 0x4a854d94, 0x1ff4a9ec},
    {"com.apple.driver.AppleT8140CLPC", 0x9bf54436, 0x569d941b},
    {"com.apple.driver.AppleT8142CLPC", 0x43708744, 0xbc5efdf0},
    {"com.apple.driver.AppleT8152CLPC", 0x485d4bfc, 0x9380c6bb},
};

static int macos_major_version(void) {
  char version[32];
  memset(version, 0, sizeof(version));
  size_t size = sizeof(version) - 1;
  if (sysctlbyname("kern.osproductversion", version, &size, NULL, 0) != 0)
    return 0;
  return atoi(version);
}

// `counter` 0 = CPU Energy report, 1 = ANE report.
static uint64_t clpc_energy_report_id(const char *bundle, int os_major,
                                      int counter) {
  if (bundle == NULL || os_major != 27) return 0;
  for (size_t i = 0;
       i < sizeof(k_clpc_drivers) / sizeof(k_clpc_drivers[0]); i++) {
    if (strcmp(k_clpc_drivers[i].bundle, bundle) != 0) continue;
    if (counter == 1) return ((uint64_t)24 << 32) | k_clpc_drivers[i].ane;
    return ((uint64_t)16 << 32) | k_clpc_drivers[i].cpu;
  }
  return 0;
}

static CFNumberRef cf_int64(int64_t value) {
  return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &value);
}

static CFDictionaryRef ir_create_clpc_channel(uint64_t driverID,
                                              uint64_t reportID,
                                              const char *name) {
  CFDictionaryRef result = NULL;
  CFNumberRef idNum = cf_int64((int64_t)reportID);
  CFNumberRef typeNum = cf_int64(1LL | (2LL << 16) | (1LL << 32));
  CFNumberRef unitNum = cf_int64((3LL << 56) | (118LL << 32));
  CFNumberRef driverNum = cf_int64((int64_t)driverID);
  CFStringRef nameStr =
      CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
  CFArrayRef legend = NULL;
  CFMutableDictionaryRef info = NULL;
  CFMutableDictionaryRef channel = NULL;
  if (idNum == NULL || typeNum == NULL || unitNum == NULL ||
      driverNum == NULL || nameStr == NULL)
    goto done;
  const void *legendValues[] = {idNum, typeNum, nameStr};
  legend =
      CFArrayCreate(kCFAllocatorDefault, legendValues, 3, &kCFTypeArrayCallBacks);
  info = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  channel = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  if (legend == NULL || info == NULL || channel == NULL) goto done;
  CFDictionarySetValue(info, CFSTR("IOReportChannelUnit"), unitNum);
  CFDictionarySetValue(channel, CFSTR("DriverID"), driverNum);
  CFDictionarySetValue(channel, CFSTR("DriverName"), CFSTR("AppleCLPC"));
  CFDictionarySetValue(channel, CFSTR("IOReportGroupName"), CFSTR("CLPC"));
  CFDictionarySetValue(channel, CFSTR("IOReportSubGroupName"),
                       CFSTR("Energy Counters"));
  CFDictionarySetValue(channel, CFSTR("IOReportChannelInfo"), info);
  CFDictionarySetValue(channel, CFSTR("LegendChannel"), legend);
  result = channel;
  channel = NULL;
done:
  if (channel != NULL) CFRelease(channel);
  if (info != NULL) CFRelease(info);
  if (legend != NULL) CFRelease(legend);
  if (nameStr != NULL) CFRelease(nameStr);
  if (driverNum != NULL) CFRelease(driverNum);
  if (unitNum != NULL) CFRelease(unitNum);
  if (typeNum != NULL) CFRelease(typeNum);
  if (idNum != NULL) CFRelease(idNum);
  return result;
}

// Returns a copy of `channels` with the CLPC CPU Energy / ANE reports added,
// or NULL when no known AppleCLPC driver is present.
CFMutableDictionaryRef hb_ir_copy_with_clpc(CFDictionaryRef channels) {
  io_iterator_t iter = 0;
  CFMutableDictionaryRef match = IOServiceMatching("AppleCLPC");
  if (match == NULL) return NULL;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) !=
      KERN_SUCCESS) {
    return NULL;
  }
  int osMajor = macos_major_version();
  CFMutableArrayRef added =
      CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
  if (added == NULL) {
    IOObjectRelease(iter);
    return NULL;
  }
  io_object_t entry;
  while ((entry = IOIteratorNext(iter)) != 0) {
    uint64_t driverID = 0;
    kern_return_t kr = IORegistryEntryGetRegistryEntryID(entry, &driverID);
    CFTypeRef bundleRef = IORegistryEntryCreateCFProperty(
        entry, CFSTR("CFBundleIdentifier"), kCFAllocatorDefault, 0);
    IOObjectRelease(entry);
    char bundle[128];
    bundle[0] = '\0';
    if (bundleRef != NULL) {
      if (CFGetTypeID(bundleRef) == CFStringGetTypeID()) {
        hb_cf_to_cstr((CFStringRef)bundleRef, bundle, sizeof(bundle));
      }
      CFRelease(bundleRef);
    }
    if (kr != KERN_SUCCESS || bundle[0] == '\0') continue;
    static const struct {
      int counter;
      const char *name;
    } reports[] = {{0, "CPU Energy"}, {1, "ANE"}};
    for (size_t r = 0; r < sizeof(reports) / sizeof(reports[0]); r++) {
      uint64_t reportID = clpc_energy_report_id(bundle, osMajor, reports[r].counter);
      if (reportID == 0) continue;
      CFDictionaryRef channel =
          ir_create_clpc_channel(driverID, reportID, reports[r].name);
      if (channel != NULL) {
        CFArrayAppendValue(added, channel);
        CFRelease(channel);
      }
    }
  }
  IOObjectRelease(iter);

  CFMutableDictionaryRef result = NULL;
  if (CFArrayGetCount(added) > 0) {
    CFArrayRef existing =
        (CFArrayRef)CFDictionaryGetValue(channels, CFSTR("IOReportChannels"));
    CFMutableArrayRef all =
        existing ? CFArrayCreateMutableCopy(kCFAllocatorDefault, 0, existing)
                 : CFArrayCreateMutable(kCFAllocatorDefault, 0,
                                        &kCFTypeArrayCallBacks);
    if (all != NULL) {
      CFArrayAppendArray(all, added, CFRangeMake(0, CFArrayGetCount(added)));
      result = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, channels);
      if (result != NULL) {
        CFDictionarySetValue(result, CFSTR("IOReportChannels"), all);
      }
      CFRelease(all);
    }
  }
  CFRelease(added);
  return result;
}

// (Channel set is built by hb_ir_copy_all_raw + filters in hb_ir_ensure.)

