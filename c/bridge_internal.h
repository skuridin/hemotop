// bridge_internal.h - Internal shared declarations for the hemotop C bridge.
// Not part of the public ABI (the public header is macos_bridge.h).
#ifndef HEMOTOP_BRIDGE_INTERNAL_H
#define HEMOTOP_BRIDGE_INTERNAL_H

#include "macos_bridge.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// Shared helpers and cached state (bridge_core.c)
// ---------------------------------------------------------------------------
typedef struct {
  int ready;
  char model_name[128];
  char current_user[64];
  int total_cores;
  int e_cores;
  int p_cores;
  int s_cores;
  int gpu_cores;
  uint64_t total_mem;
  uint64_t page_size;
} hemotop_hw_info_t;
extern hemotop_hw_info_t hb_hw;

typedef struct {
  char *buf;
  size_t cap;
} hemotop_sysctl_buf_t;

void hb_cf_to_cstr(CFStringRef s, char *buf, size_t n);
int hb_cfnumber_to_ll(CFTypeRef ref, long long *out);
uint64_t hb_monotonic_ns(void);
int hb_ensure_timebase(void);
size_t hb_copy_bounded(char *dst, size_t dst_size, const char *src,
                       size_t src_limit);
void hb_sysctl_buf_free(hemotop_sysctl_buf_t *sb);
int hb_sysctl_fetch(int *mib, unsigned mib_len, hemotop_sysctl_buf_t *sb,
                    size_t min_cap, size_t max_cap, size_t slop,
                    size_t *out_len);
mach_port_t hb_host_port(void);
void hb_ensure_static_info(void);

// ---------------------------------------------------------------------------
// IOReport shared API / pre-parsed channel tables
// ---------------------------------------------------------------------------

typedef void *hemotop_ir_sub_t;
typedef CFDictionaryRef (*ir_copy_group_fn)(CFStringRef, CFStringRef, uint64_t,
                                            uint64_t, uint64_t);
typedef void (*ir_merge_fn)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
typedef hemotop_ir_sub_t (*ir_create_sub_fn)(void *, CFMutableDictionaryRef,
                                            CFMutableDictionaryRef *, uint64_t,
                                            CFTypeRef);
typedef CFDictionaryRef (*ir_create_samples_fn)(hemotop_ir_sub_t,
                                                CFMutableDictionaryRef,
                                                CFTypeRef);
typedef CFStringRef (*ir_chan_str_fn)(CFDictionaryRef);
typedef int32_t (*ir_state_count_fn)(CFDictionaryRef);
typedef CFStringRef (*ir_state_name_fn)(CFDictionaryRef, int32_t);
typedef int64_t (*ir_state_res_fn)(CFDictionaryRef, int32_t);
typedef int64_t (*ir_simple_get_fn)(CFDictionaryRef, int32_t);

typedef struct {
  ir_copy_group_fn CopyGroup;
  ir_merge_fn Merge;
  ir_create_sub_fn CreateSubscription;
  ir_create_samples_fn CreateSamples;
  ir_chan_str_fn ChannelGetGroup;
  ir_chan_str_fn ChannelGetSubGroup;
  ir_chan_str_fn ChannelGetChannelName;
  ir_chan_str_fn ChannelGetUnitLabel;
  ir_state_count_fn StateGetCount;
  ir_state_name_fn StateGetNameForIndex;
  ir_state_res_fn StateGetResidency;
  ir_simple_get_fn SimpleGetIntegerValue;
} hemotop_ir_api_t;
extern hemotop_ir_api_t hb_ir_api;
extern mach_timebase_info_data_t hb_tb;

// ---- pre-parsed channel tables (zero CFString/atof/sscanf per steady tick) --
#define IR_MAX_STATES 64
#define IR_MAX_KEYED 48
#define IR_NO_KEY_SLOT 0xFFFF

enum {
  IR_ROLE_SKIP = 0,
  IR_ROLE_CLPC_CPU,
  IR_ROLE_CLPC_ANE,
  IR_ROLE_EM_CPU_TOTAL,
  IR_ROLE_EM_CPU_TYPED,
  IR_ROLE_EM_GPU_NAMED,
  IR_ROLE_EM_GPU_ALIAS,
  IR_ROLE_EM_GPU_SRAM,
  IR_ROLE_EM_ANE_NAMED,
  IR_ROLE_EM_ANE_BLOCK,
  IR_ROLE_EM_DRAM_NAMED,
  IR_ROLE_EM_DRAM_BLOCK,
  IR_ROLE_GPU_GPUPH,
  IR_ROLE_CPU_E_COMPLEX,
  IR_ROLE_CPU_E_CORES,
  IR_ROLE_CPU_P_COMPLEX,
  IR_ROLE_CPU_P_CORES,
  IR_ROLE_CPU_S_COMPLEX,
  IR_ROLE_CPU_M_CORES,
  IR_ROLE_CPU_S_CORES,
  IR_ROLE_AMC_EXACT,
  IR_ROLE_AMC_TOTAL,
  IR_ROLE_AMC_PRIM,
  IR_ROLE_AMC_PART,
  IR_ROLE_AMC_CLIENT,
  IR_ROLE_AMC_ANE,
  IR_ROLE_PMP_AMCC_DCS_BW,
  IR_ROLE_PMP_ANE_AF_BW,
  IR_ROLE_PMP_ANE_UTIL,
  IR_ROLE_PMP_DRAM_BW,
  IR_ROLE_PMP_CPU_POWER
};

typedef struct {
  uint8_t role;
  uint8_t state_count;
  uint8_t dir;
  uint8_t is_simple;
  uint16_t key_slot;
  uint16_t reserved;
  double unit_scale;
  uint64_t active_mask;
  double state_val[IR_MAX_STATES];
  uint64_t prev_res[IR_MAX_STATES];
  uint64_t prev_simple;
} ir_ch_entry_t;

typedef struct {
  char grp[16];
  char chn[64];
  uint8_t family; // 0=AMCC DCS BW, 1=ANE AF BW, 2=PMP CPU power
  uint8_t kind;
} ir_key_slot_t;

typedef struct {
  hemotop_ir_sub_t sub;
  CFMutableDictionaryRef channels;
  CFMutableDictionaryRef subbed;
  ir_ch_entry_t *entries;
  int count;
  int is_pmp;
  int include_energy;
  int have_prev;
  uint64_t prev_time;
  ir_key_slot_t keys[IR_MAX_KEYED];
  int key_count;
} ir_stream_t;

typedef struct {
  int valid;
  double dram_rw_gbs;
  double dram_comb_gbs;
  double ane_rw_gbs;
  double ane_comb_gbs;
  double ane_active_pct;
  double cpu_power_w;
} pmp_metrics_t;

#define IR_MAX_FREQS 64
#define HEMOTOP_MAX_ANE_SERVICES 4

typedef struct {
  void *dl;
  int ready;
  int failed;
  int em_cpu_gated;
  int em_cpu_zero_ticks;
  int ane_powered; // H11ANEIn state at the last sample, -1 when unknown
  ir_stream_t main;
  ir_stream_t pmp;
  int pmp_ready;
  int has_ane_util;
  int pmp_cooldown;
  pmp_metrics_t pmp_metrics;
  // Frequency tables (MHz) loaded from pmgr voltage-states properties.
  uint32_t gpu_freqs[IR_MAX_FREQS];
  int gpu_freq_count;
  uint32_t ecpu_freqs[IR_MAX_FREQS];
  int ecpu_freq_count;
  uint32_t pcpu_freqs[IR_MAX_FREQS];
  int pcpu_freq_count;
  uint32_t scpu_freqs[IR_MAX_FREQS];
  int scpu_freq_count;
  io_service_t ane_svcs[HEMOTOP_MAX_ANE_SERVICES];
  int ane_svc_count;
  int ane_exclave;
} hemotop_ir_state_t;
extern hemotop_ir_state_t hb_ir_state;

// IOReport channel classification/filtering (ioreport_channels.c)
double hb_ir_energy_unit_scale(CFStringRef unitRef);
uint16_t hb_ir_key_slot(ir_stream_t *st, const char *grp, const char *chn,
                        uint8_t family, uint8_t kind);
int hb_ir_classify_main_role(const char *grp, const char *sub, const char *chn,
                             uint8_t *dir_out);
int hb_ir_classify_pmp_role(const char *grp, const char *sub, const char *chn,
                            int include_energy, uint8_t *dir_out);
CFDictionaryRef hb_ir_copy_all_raw(void);
CFDictionaryRef hb_ir_filter_main_channels(CFDictionaryRef raw);
CFDictionaryRef hb_ir_filter_pmp_channels(CFDictionaryRef raw,
                                          int include_energy,
                                          int *has_ane_util);
CFMutableDictionaryRef hb_ir_copy_with_clpc(CFDictionaryRef channels);

// IOReport init, table construction, cleanup (ioreport_init.c)
int hb_ir_ensure(void);
int hb_ir_table_build(ir_stream_t *st, CFDictionaryRef sample);
void hb_ir_table_store_raw(ir_stream_t *st, CFDictionaryRef sample);
void hb_ir_collect_ane_services(void);
int hb_ir_read_any_ane_powered(void);
void hb_ir_cleanup_state(void);

// ---------------------------------------------------------------------------
// Sensors: SMC, HID, thermal, fans, battery/power (sensors.c, hid.c, power.c)
// ---------------------------------------------------------------------------
typedef struct {
  int has_battery;
  int battery_pct;
  int battery_charging;
  double battery_power_w;
  int adapter_watts;
  int on_ac_power;
  char power_source[48];
} hemotop_power_info_t;

void hb_smc_ensure(void);
void hb_smc_load_temp_keys(void);
int hb_smc_is_open(void);
double hb_smc_read_system_power(void);
double hb_smc_read_dram_power(void);
void hb_smc_cleanup(void);
void hb_hid_core_temps(double *cpu, double *gpu);
void hb_hid_fill_missing_temps(double *cpu, double *gpu);
void hb_hid_cleanup(void);
void hb_thermal_cleanup(void);
int hb_read_thermal_level(void);
int hb_read_fan_info(int *count_out, int *rpms, int *readable, int max);
void hb_compute_temps(double *out_cpu, double *out_gpu);
void hb_refresh_power_info(int force);
const hemotop_power_info_t *hb_power_info(void);
void hb_power_reset(void);

// ---------------------------------------------------------------------------
// System metrics: CPU/memory/net-disk (sysmetrics.c), processes (procs.c)
// ---------------------------------------------------------------------------
void hb_net_cleanup_state(void);
void hb_sysmetrics_reset(void);
void hb_proc_cleanup_state(void);

// ---------------------------------------------------------------------------
// Terminal (tty.c)
// ---------------------------------------------------------------------------
void hb_tty_reset(void);

#endif // HEMOTOP_BRIDGE_INTERNAL_H
