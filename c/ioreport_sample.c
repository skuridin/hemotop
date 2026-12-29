// ioreport_sample.c - IOReport raw uint64_t diffing, main/PMP sampling,
// SoC power/bandwidth/temperature/fan assembly (hemotop_sample_soc).

#include "bridge_internal.h"

#include <errno.h>
#include <string.h>
#include <time.h>

static void sleep_ms(int ms) {
  if (ms <= 0) return;
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000);
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
}

// ===========================================================================
// SoC sampling
// ===========================================================================

typedef struct {
  int present;
  double weighted_freq;
  int64_t active_time;
  int64_t total_time;
} hemotop_cluster_agg_t;

static void cluster_add(hemotop_cluster_agg_t *c, double weighted, int64_t active,
                        int64_t total) {
  if (total <= 0) return;
  c->present = 1;
  c->weighted_freq += weighted;
  c->active_time += active;
  c->total_time += total;
}
static int cluster_freq(const hemotop_cluster_agg_t *c) {
  if (!c->present || c->total_time <= 0 || c->active_time <= 0 || c->weighted_freq <= 0.0)
    return 0;
  return (int)(c->weighted_freq / (double)c->active_time);
}

typedef struct {
  int64_t read;
  int64_t write;
  int64_t combined;
} hemotop_amc_acc_t;

// AMC roles are consecutive (EXACT, TOTAL, PRIM, PART, CLIENT, ANE).
#define IR_AMC_DRAM_SLOTS 5
#define IR_AMC_SLOTS 6
#define IR_AMC_IDX(role) ((int)(role) - (int)IR_ROLE_AMC_EXACT)

typedef struct {
  hemotop_cluster_agg_t eComplex, eCores, pComplex, pCores, sComplex, mCores,
      sCores;
  double gpu_active;
  int gpu_freq_mhz;
  hemotop_amc_acc_t amc[IR_AMC_SLOTS];
  double cpuTotalEnergyW, cpuTypedEnergyW;
  double clpcCpuW, clpcAneW;
  double gpuEnergyNamedW, gpuEnergyAliasW, gpuSramW;
  double aneBlockEnergyW, aneNamedEnergyW;
  double dramBlockEnergyW, dramNamedEnergyW;
} ir_main_acc_t;

static void ir_state_add_simple(ir_main_acc_t *a, uint8_t role,
                                const ir_ch_entry_t *e, uint64_t d, double durSec) {
  switch (role) {
    case IR_ROLE_CLPC_CPU: {
      double w = (double)d / 1e9 / durSec;
      if (w > 0.0 && w > a->clpcCpuW) a->clpcCpuW = w;
      break;
    }
    case IR_ROLE_CLPC_ANE: {
      double w = (double)d / 1e9 / durSec;
      if (w > 0.0 && w > a->clpcAneW) a->clpcAneW = w;
      break;
    }
    case IR_ROLE_EM_CPU_TOTAL:
      a->cpuTotalEnergyW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_EM_CPU_TYPED:
      a->cpuTypedEnergyW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_EM_GPU_NAMED:
      a->gpuEnergyNamedW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_EM_GPU_ALIAS:
      a->gpuEnergyAliasW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_EM_GPU_SRAM:
      a->gpuSramW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_EM_ANE_NAMED:
      a->aneNamedEnergyW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_EM_ANE_BLOCK:
      a->aneBlockEnergyW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_EM_DRAM_NAMED:
      a->dramNamedEnergyW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_EM_DRAM_BLOCK:
      a->dramBlockEnergyW += (double)d * e->unit_scale / durSec;
      break;
    case IR_ROLE_AMC_EXACT:
    case IR_ROLE_AMC_TOTAL:
    case IR_ROLE_AMC_PRIM:
    case IR_ROLE_AMC_PART:
    case IR_ROLE_AMC_CLIENT:
    case IR_ROLE_AMC_ANE: {
      hemotop_amc_acc_t *acc = &a->amc[IR_AMC_IDX(role)];
      if (e->dir == 1) acc->read += (int64_t)d;
      else if (e->dir == 2) acc->write += (int64_t)d;
      else acc->combined += (int64_t)d;
      break;
    }
    default:
      break;
  }
}

static void ir_active_weights(const ir_ch_entry_t *e, const uint64_t *d, int n,
                              uint64_t *total_out, uint64_t *active_out,
                              double *weighted_out) {
  uint64_t total = 0, active = 0;
  double wf = 0.0;
  for (int s = 0; s < n; s++) {
    uint64_t dv = d[s];
    total += dv;
    if (e->active_mask & (1ULL << s)) {
      active += dv;
      wf += e->state_val[s] * (double)dv;
    }
  }
  *total_out = total;
  *active_out = active;
  *weighted_out = wf;
}

static hemotop_cluster_agg_t *ir_cluster_for_role(ir_main_acc_t *a,
                                                  uint8_t role) {
  switch (role) {
    case IR_ROLE_CPU_E_COMPLEX: return &a->eComplex;
    case IR_ROLE_CPU_E_CORES: return &a->eCores;
    case IR_ROLE_CPU_P_COMPLEX: return &a->pComplex;
    case IR_ROLE_CPU_P_CORES: return &a->pCores;
    case IR_ROLE_CPU_S_COMPLEX: return &a->sComplex;
    case IR_ROLE_CPU_M_CORES: return &a->mCores;
    case IR_ROLE_CPU_S_CORES: return &a->sCores;
    default: return NULL;
  }
}

static double ir_weighted_avg(const ir_ch_entry_t *e, const uint64_t *d, int n,
                              int active_only) {
  double tot = 0.0, weighted = 0.0;
  for (int s = 0; s < n; s++) {
    if (active_only && !(e->active_mask & (1ULL << s))) continue;
    double dv = (double)d[s];
    tot += dv;
    weighted += e->state_val[s] * dv;
  }
  return tot > 0.0 ? weighted / tot : 0.0;
}

static int ir_sample_count_matches(ir_stream_t *st, CFDictionaryRef sample) {
  CFArrayRef arr =
      (CFArrayRef)CFDictionaryGetValue(sample, CFSTR("IOReportChannels"));
  return arr != NULL && CFArrayGetCount(arr) == st->count;
}

// O(N) pure-C delta consumption for the main (CPU+GPU+CLPC+EM/AMC) stream.
static void ir_consume_main(ir_stream_t *st, CFDictionaryRef sample,
                            double durSec, ir_main_acc_t *a) {
  CFArrayRef arr =
      (CFArrayRef)CFDictionaryGetValue(sample, CFSTR("IOReportChannels"));
  for (int i = 0; i < st->count; i++) {
    ir_ch_entry_t *e = &st->entries[i];
    uint8_t role = e->role;
    if (role == IR_ROLE_SKIP) continue;
    CFDictionaryRef item = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, i);
    if (item == NULL) continue;
    if (e->is_simple) {
      int64_t sv = hb_ir_api.SimpleGetIntegerValue(item, 0);
      uint64_t cur = sv > 0 ? (uint64_t)sv : 0;
      uint64_t d = cur >= e->prev_simple ? cur - e->prev_simple : 0;
      e->prev_simple = cur;
      if (d == 0) continue;
      ir_state_add_simple(a, role, e, d, durSec);
      continue;
    }
    int n = e->state_count;
    uint64_t d[IR_MAX_STATES];
    for (int s = 0; s < n; s++) {
      int64_t rv = hb_ir_api.StateGetResidency(item, s);
      uint64_t cur = rv > 0 ? (uint64_t)rv : 0;
      uint64_t dv = cur >= e->prev_res[s] ? cur - e->prev_res[s] : 0;
      e->prev_res[s] = cur;
      d[s] = dv;
    }
    if (role == IR_ROLE_GPU_GPUPH) {
      uint64_t total = 0, active = 0;
      double wf = 0.0;
      ir_active_weights(e, d, n, &total, &active, &wf);
      if (total > 0) a->gpu_active = (double)active / (double)total * 100.0;
      if (active > 0 && hb_ir_state.gpu_freq_count > 0)
        a->gpu_freq_mhz = (int)(wf / (double)active);
    } else {
      hemotop_cluster_agg_t *cluster = ir_cluster_for_role(a, role);
      if (cluster != NULL) {
        uint64_t total = 0, active = 0;
        double wf = 0.0;
        ir_active_weights(e, d, n, &total, &active, &wf);
        if (total > 0) cluster_add(cluster, wf, (int64_t)active, (int64_t)total);
      }
    }
  }
}

// O(N) pure-C delta consumption for the separate PMP stream (sampled 2 s).
static void ir_consume_pmp(ir_stream_t *st, CFDictionaryRef sample,
                           double intervalSec, pmp_metrics_t *out) {
  CFArrayRef arr =
      (CFArrayRef)CFDictionaryGetValue(sample, CFSTR("IOReportChannels"));
  double keymax[IR_MAX_KEYED];
  memset(keymax, 0, sizeof(keymax));
  double dramRead = 0.0, dramWrite = 0.0, dramComb = 0.0;
  double aneRead = 0.0, aneWrite = 0.0, aneComb = 0.0;
  double aneActive = 0.0;
  for (int i = 0; i < st->count; i++) {
    ir_ch_entry_t *e = &st->entries[i];
    uint8_t role = e->role;
    if (role == IR_ROLE_SKIP) continue;
    CFDictionaryRef item = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, i);
    if (item == NULL) continue;
    if (e->is_simple) {
      int64_t sv = hb_ir_api.SimpleGetIntegerValue(item, 0);
      uint64_t cur = sv > 0 ? (uint64_t)sv : 0;
      uint64_t d = cur >= e->prev_simple ? cur - e->prev_simple : 0;
      e->prev_simple = cur;
      if (role == IR_ROLE_PMP_DRAM_BW && d > 0 && intervalSec > 0.0) {
        double gbs = (double)d / intervalSec / 1e9;
        if (e->dir == 3) dramComb += gbs;
        else if (e->dir == 1) dramRead += gbs;
        else if (e->dir == 2) dramWrite += gbs;
      }
      continue;
    }
    int n = e->state_count;
    uint64_t d[IR_MAX_STATES];
    for (int s = 0; s < n; s++) {
      int64_t rv = hb_ir_api.StateGetResidency(item, s);
      uint64_t cur = rv > 0 ? (uint64_t)rv : 0;
      uint64_t dv = cur >= e->prev_res[s] ? cur - e->prev_res[s] : 0;
      e->prev_res[s] = cur;
      d[s] = dv;
    }
    if (role == IR_ROLE_PMP_ANE_UTIL) {
      uint64_t total = 0, active = 0;
      for (int s = 0; s < n; s++) {
        total += d[s];
        if (e->active_mask & (1ULL << s)) active += d[s];
      }
      if (total > 0) {
        double pct = (double)active / (double)total * 100.0;
        if (pct > aneActive) aneActive = pct;
      }
    } else if (role == IR_ROLE_PMP_AMCC_DCS_BW ||
               role == IR_ROLE_PMP_ANE_AF_BW ||
               role == IR_ROLE_PMP_CPU_POWER) {
      double avg =
          ir_weighted_avg(e, d, n, role == IR_ROLE_PMP_AMCC_DCS_BW);
      if (e->key_slot != 0xFFFF && avg > keymax[e->key_slot])
        keymax[e->key_slot] = avg;
    }
  }
  double cpuPower = 0.0;
  for (int k = 0; k < st->key_count; k++) {
    double v = keymax[k];
    if (v <= 0.0) continue;
    uint8_t fam = st->keys[k].family;
    uint8_t kind = st->keys[k].kind;
    if (fam == 0) {
      if (kind == 1) dramRead += v;
      else if (kind == 2) dramWrite += v;
      else if (kind == 3) dramComb += v;
    } else if (fam == 1) {
      if (kind == 0) aneRead += v;
      else if (kind == 1) aneWrite += v;
      else if (kind == 2) aneComb += v;
    } else if (fam == 2) {
      cpuPower += v;
    }
  }
  out->valid = 1;
  out->dram_read_gbs = dramRead;
  out->dram_write_gbs = dramWrite;
  out->dram_comb_gbs = dramComb;
  out->ane_read_gbs = aneRead;
  out->ane_write_gbs = aneWrite;
  out->ane_comb_gbs = aneComb;
  out->ane_active_pct = aneActive;
  out->cpu_power_w = cpuPower;
}

// Save only raw counters. The sample dictionary can be released before waiting.
static int ir_take_baseline(ir_stream_t *stream) {
  stream->have_prev = 0;
  if (stream->sub == NULL || stream->channels == NULL) return 0;
  CFDictionaryRef sample = hb_ir_api.CreateSamples(stream->sub, stream->channels, NULL);
  stream->prev_time = mach_absolute_time();
  if (sample == NULL) return 0;
  if ((stream->entries && ir_sample_count_matches(stream, sample)) ||
      hb_ir_table_build(stream, sample)) {
    hb_ir_table_store_raw(stream, sample);
    stream->have_prev = 1;
  }
  CFRelease(sample);
  return stream->have_prev;
}

static double elapsed_seconds(const ir_stream_t *stream, uint64_t now) {
  if (now <= stream->prev_time || hb_tb.denom == 0) return 0;
  return (double)(now - stream->prev_time) * hb_tb.numer / hb_tb.denom / 1e9;
}

// Hold a good PMP reading for the intervening tick only. A failed refresh
// invalidates it, so the display cannot silently retain stale bandwidth.
static void ir_pmp_sample_update(void) {
  ir_stream_t *pmp = &hb_ir_state.pmp;
  hb_ir_state.pmp_metrics.valid = 0;
  if (!pmp->have_prev) return;
  pmp->have_prev = 0;
  CFDictionaryRef sample = hb_ir_api.CreateSamples(pmp->sub, pmp->channels, NULL);
  uint64_t now = mach_absolute_time();
  if (sample == NULL) return;
  double seconds = elapsed_seconds(pmp, now);
  if (seconds > 0 && ir_sample_count_matches(pmp, sample)) {
    ir_consume_pmp(pmp, sample, seconds, &hb_ir_state.pmp_metrics);
    pmp->prev_time = now;
    pmp->have_prev = 1;
  }
  CFRelease(sample);
}

// H11ANEIn power domain: 1 powered, 0 idle, -1 unreadable or not needed because
// PMP reports ANE utilization.
static int ir_read_ane_powered(void) {
  return hb_ir_state.has_ane_util ? -1 : hb_ir_read_any_ane_powered();
}

// Take a baseline for each stream that lacks one: at startup and after a failure.
static void ir_seed(void) {
  if (hb_ir_ensure() != 0) return;
  if (!hb_ir_state.main.have_prev) {
    if (!ir_take_baseline(&hb_ir_state.main)) return;
    if (!hb_ir_state.has_ane_util && hb_ir_state.ane_svc_count < 0)
      hb_ir_collect_ane_services();
    hb_ir_state.ane_powered = ir_read_ane_powered();
  }
  if (hb_ir_state.pmp_ready && !hb_ir_state.pmp.have_prev)
    ir_take_baseline(&hb_ir_state.pmp);
}

// Measure since the previous sample. This sample becomes the next baseline.
static int ir_measure(hemotop_soc_sample_t *out) {
  ir_stream_t *main = &hb_ir_state.main;
  if (!main->have_prev) return 0;
  main->have_prev = 0;
  CFDictionaryRef sample = hb_ir_api.CreateSamples(main->sub, main->channels, NULL);
  uint64_t now = mach_absolute_time();
  if (sample == NULL) return 0;
  double intervalSec = elapsed_seconds(main, now);
  if (intervalSec <= 0 || !ir_sample_count_matches(main, sample)) {
    CFRelease(sample);
    return 0;
  }
  ir_main_acc_t a = {0};
  ir_consume_main(main, sample, intervalSec, &a);
  main->prev_time = now;
  main->have_prev = 1;
  CFRelease(sample);
  int aneBefore = hb_ir_state.ane_powered;
  int aneNow = ir_read_ane_powered();
  hb_ir_state.ane_powered = aneNow;

  // PMP retains its own baseline across main windows and holds values on odd ticks.
  if (hb_ir_state.pmp_ready) {
    if (hb_ir_state.pmp_cooldown > 0) {
      hb_ir_state.pmp_cooldown--;
    } else {
      ir_pmp_sample_update();
      hb_ir_state.pmp_cooldown = 1;
    }
  }
  const pmp_metrics_t *pm = &hb_ir_state.pmp_metrics;
  int havePmp = pm->valid;

  // CPU cluster frequencies: E from EACC complex (or EACC core aggregate),
  // P from PACC0_MCPU* aggregate (or PACC0 complex), S from PACC0_PCPU*
  // aggregate (or PACC0 complex / SACC).
  int eFreq = cluster_freq(&a.eComplex);
  if (eFreq == 0) eFreq = cluster_freq(&a.eCores);
  int pFreq = a.mCores.present ? cluster_freq(&a.mCores) : cluster_freq(&a.pComplex);
  if (pFreq == 0) pFreq = cluster_freq(&a.pCores);
  int sFreq = 0;
  if (hb_hw.s_cores > 0) {
    if (a.sCores.present) sFreq = cluster_freq(&a.sCores);
    else if (a.sComplex.present) sFreq = cluster_freq(&a.sComplex);
    else if (a.pComplex.present) sFreq = cluster_freq(&a.pComplex);
  }

  // Power: CPU via CLPC -> Energy Model -> PMP histograms. The EM->PMP gate
  // latches after 3 zero EM ticks and clears again once EM reports positive.
  double cpuPower = (a.cpuTotalEnergyW > 0) ? a.cpuTotalEnergyW : a.cpuTypedEnergyW;
  double pmpCpuW = havePmp ? pm->cpu_power_w : 0.0;
  if (cpuPower > 0) {
    hb_ir_state.em_cpu_zero_ticks = 0;
    hb_ir_state.em_cpu_gated = 0;
  } else if (pmpCpuW > 0) {
    if (hb_ir_state.em_cpu_zero_ticks < 3) hb_ir_state.em_cpu_zero_ticks++;
    if (hb_ir_state.em_cpu_zero_ticks >= 3) hb_ir_state.em_cpu_gated = 1;
  }
  if (hb_ir_state.em_cpu_gated) cpuPower = pmpCpuW;
  if (a.clpcCpuW > 0 && a.clpcCpuW < 1000.0) cpuPower = a.clpcCpuW;

  double gpuPower = (a.gpuEnergyNamedW > 0) ? a.gpuEnergyNamedW : a.gpuEnergyAliasW;

  double anePower = (a.aneBlockEnergyW > 0) ? a.aneBlockEnergyW : a.aneNamedEnergyW;
  if (a.clpcAneW > 0 && a.clpcAneW < 1000.0) anePower = a.clpcAneW;

  // DRAM power: Energy Model preferred, SMC PZD* fallback when EM is zero.
  double dramPower = (a.dramBlockEnergyW > 0) ? a.dramBlockEnergyW : a.dramNamedEnergyW;
  if (dramPower <= 0.0 && hb_smc_is_open()) {
    double smcDramW = hb_smc_read_dram_power();
    if (smcDramW > 0.0) dramPower = smcDramW;
  }

  // DRAM bandwidth: AMC Stats direct counters, else PMP AMCC histograms.
  int64_t dramRead = 0, dramWrite = 0;
  for (int i = 0; i < IR_AMC_IDX(IR_ROLE_AMC_CLIENT); i++) {
    const hemotop_amc_acc_t *acc = &a.amc[i];
    if (acc->read + acc->write > 0) {
      dramRead = acc->read;
      dramWrite = acc->write;
      break;
    }
    if (acc->combined > 0) {
      dramRead = acc->combined / 2;
      dramWrite = acc->combined - dramRead;
      break;
    }
  }
  if (dramRead + dramWrite == 0) {
    const hemotop_amc_acc_t *client = &a.amc[IR_AMC_IDX(IR_ROLE_AMC_CLIENT)];
    if (client->read + client->write > 0) {
      dramRead = client->read;
      dramWrite = client->write;
    }
  }
  double dramBwGBs = 0.0;
  if (dramRead + dramWrite > 0) {
    dramBwGBs = (double)(dramRead + dramWrite) / intervalSec / 1e9;
  } else if (havePmp) {
    double rd = pm->dram_read_gbs;
    double wr = pm->dram_write_gbs;
    double comb = pm->dram_comb_gbs;
    if (comb > 0.0) {
      if (rd + wr <= 0.0) {
        rd = comb / 2.0;
        wr = comb - rd;
      } else {
        double scale = comb / (rd + wr);
        rd *= scale;
        wr = comb - rd;
      }
    }
    dramBwGBs = rd + wr;
  }

  // ANE bandwidth: AMC RD/WR, else PMP AF BW split, else combined.
  const hemotop_amc_acc_t *amcAne = &a.amc[IR_AMC_IDX(IR_ROLE_AMC_ANE)];
  double aneBwGBs = 0.0;
  if (amcAne->read + amcAne->write > 0) {
    aneBwGBs = (double)(amcAne->read + amcAne->write) / intervalSec / 1e9;
  } else if (havePmp) {
    double rd = pm->ane_read_gbs;
    double wr = pm->ane_write_gbs;
    double comb = pm->ane_comb_gbs;
    if (rd + wr > 0.0) aneBwGBs = rd + wr;
    else aneBwGBs = comb;
  }
  int haveAneBw = aneBwGBs > 0.0;

  // ANE utilization fallback when no PMP util channel, no ANE bandwidth, and no
  // ANE energy: H11ANEIn power state averaged over both ends of the window.
  double aneActive = havePmp ? pm->ane_active_pct : 0.0;
  int anePowered = 0, aneExclave = 0;
  if (aneNow >= 0 && !haveAneBw && anePower <= 0.0) {
    aneActive = aneBefore >= 0 ? 50.0 * (aneBefore + aneNow) : 100.0 * aneNow;
    anePowered = 1;
    aneExclave = hb_ir_state.ane_exclave;
  }

  double systemPower = hb_smc_is_open() ? hb_smc_read_system_power() : 0.0;

  out->e_freq_mhz = eFreq;
  out->p_freq_mhz = pFreq;
  out->s_freq_mhz = sFreq;
  out->gpu_active_pct = a.gpu_active;
  out->gpu_freq_mhz = a.gpu_freq_mhz;
  out->cpu_w = cpuPower;
  out->gpu_w = gpuPower;
  out->gpu_sram_w = a.gpuSramW;
  out->ane_w = anePower;
  out->dram_w = dramPower;
  out->system_w = systemPower;
  out->dram_bw_gb_s = dramBwGBs;
  out->ane_bw_gb_s = aneBwGBs;
  out->ane_active_pct = aneActive;
  out->ane_powered = anePowered;
  out->ane_exclave = aneExclave;
  out->dead_energy_counters =
      (gpuPower > 0.0 && cpuPower == 0.0 && dramPower == 0.0) ? 1 : 0;

  return 1;
}

int32_t hemotop_sample_soc(int32_t duration_ms, hemotop_soc_sample_t *out) {
  if (out == NULL) return 0;
  memset(out, 0, sizeof(*out));
  hb_ensure_static_info();
  if (duration_ms > 0) {
    hb_ir_state.main.have_prev = 0;
    ir_seed();
    if (hb_ir_state.main.have_prev) sleep_ms(duration_ms);
  }
  int sampled = ir_measure(out);
  if (!sampled) {
    // A missed frame breaks the two-tick PMP interval. Seed both streams
    // together on recovery instead of carrying stale bandwidth across the gap.
    hb_ir_state.pmp.have_prev = 0;
    hb_ir_state.pmp_metrics.valid = 0;
    hb_ir_state.pmp_cooldown = 0;
    if (hb_smc_is_open()) out->system_w = hb_smc_read_system_power();
  }
  ir_seed();

  hb_compute_temps(&out->cpu_temp_c, &out->gpu_temp_c);
  int thermal = hb_read_thermal_level();

  // Before the fans: whether a battery is present decides how zero RPM is read.
  hb_refresh_power_info(0);
  const hemotop_power_info_t *pi = hb_power_info();

  int fanCount = 0;
  int rpms[8] = {0};
  int readable[8] = {0};
  hb_read_fan_info(&fanCount, rpms, readable, 8);

  out->thermal_level = thermal;
  out->fan_count = fanCount;
  out->fan0_rpm = fanCount > 0 ? rpms[0] : 0;
  out->fan0_readable = fanCount > 0 ? readable[0] : 0;
  out->fan1_rpm = fanCount > 1 ? rpms[1] : 0;
  out->fan1_readable = fanCount > 1 ? readable[1] : 0;
  out->has_battery = pi->has_battery;
  out->battery_pct = pi->battery_pct;
  out->battery_charging = pi->battery_charging;
  out->on_ac_power = pi->on_ac_power;
  out->battery_power_w = pi->battery_power_w;
  out->adapter_watts = pi->adapter_watts;
  return sampled;
}
