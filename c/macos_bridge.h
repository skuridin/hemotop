// macos_bridge.h - Read-only macOS Apple Silicon telemetry + terminal bridge
// for hemotop. Every exported symbol is prefixed `hemotop_`.
//
// Strictly read-only: no SMC writes, no signals sent to other processes,
// no configuration files.
#ifndef HEMOTOP_MACOS_BRIDGE_H
#define HEMOTOP_MACOS_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Static hardware / session info (queried once, cached).
// ---------------------------------------------------------------------------
typedef struct {
  int32_t total_cores;
  int32_t e_cores;
  int32_t p_cores;
  int32_t s_cores;
  int32_t gpu_cores;
  int32_t reserved;
  uint64_t total_mem_bytes;
} hemotop_static_info_t;

// ---------------------------------------------------------------------------
// One SoC telemetry sample.
// ---------------------------------------------------------------------------
typedef struct {
  double gpu_active_pct;
  double cpu_w;
  double gpu_w;
  double gpu_sram_w;
  double ane_w;
  double dram_w;
  double system_w;
  double dram_bw_gb_s;
  double ane_bw_gb_s;
  double ane_active_pct;
  double cpu_temp_c;
  double gpu_temp_c;
  double battery_power_w;
  int32_t e_freq_mhz;
  int32_t p_freq_mhz;
  int32_t s_freq_mhz;
  int32_t gpu_freq_mhz;
  int32_t ane_powered;
  int32_t ane_exclave;
  int32_t thermal_level;
  int32_t fan_count;
  int32_t fan0_rpm;
  int32_t fan0_readable;
  int32_t fan1_rpm;
  int32_t fan1_readable;
  int32_t has_battery;
  int32_t battery_pct;
  int32_t battery_charging;
  int32_t on_ac_power;
  int32_t adapter_watts;
  int32_t dead_energy_counters;
} hemotop_soc_sample_t;

// ---------------------------------------------------------------------------
// Memory / swap / uptime.
// ---------------------------------------------------------------------------
typedef struct {
  uint64_t total_bytes;
  uint64_t used_bytes;
  uint64_t swap_total_bytes;
  uint64_t swap_used_bytes;
  uint64_t uptime_sec;
} hemotop_mem_sample_t;

// ---------------------------------------------------------------------------
// Network / disk / volumes. Rates are -1 until a usable delta exists.
// ---------------------------------------------------------------------------
typedef struct {
  double net_in_bps;
  double net_out_bps;
  double disk_read_kbs;
  double disk_write_kbs;
  int32_t eth_speed_mbps;
  int32_t volume_count;
} hemotop_net_disk_sample_t;

typedef struct {
  uint64_t total_bytes;
  uint64_t used_bytes;
  uint64_t avail_bytes;
} hemotop_volume_bytes_t;

// ---------------------------------------------------------------------------
// Processes.
// ---------------------------------------------------------------------------
typedef struct {
  double cpu_pct;
  double gpu_ms_per_s;
  double cpu_time_sec;
  uint64_t mem_kib;
  int32_t pid;
  int32_t usage_flags;
} hemotop_proc_entry_t;

#define HEMOTOP_PROC_USAGE_VALID 1
#define HEMOTOP_PROC_CPU_DELTA_VALID 2

// TTY poll event codes (returned by hemotop_tty_poll_event).
#define HEMOTOP_TTY_EVENT_NONE 0
#define HEMOTOP_TTY_EVENT_QUIT 1
#define HEMOTOP_TTY_EVENT_RESIZE 2
#define HEMOTOP_TTY_EVENT_UP 3
#define HEMOTOP_TTY_EVENT_DOWN 4
#define HEMOTOP_TTY_EVENT_LEFT 5
#define HEMOTOP_TTY_EVENT_RIGHT 6
#define HEMOTOP_TTY_EVENT_HOME 7
#define HEMOTOP_TTY_EVENT_END 8
#define HEMOTOP_TTY_EVENT_ENTER 9
#define HEMOTOP_TTY_EVENT_SPACE 10
#define HEMOTOP_TTY_EVENT_BACKSPACE 11
#define HEMOTOP_TTY_EVENT_ESCAPE 12
#define HEMOTOP_TTY_EVENT_CHAR 13
#define HEMOTOP_TTY_EVENT_PAGE_UP 14
#define HEMOTOP_TTY_EVENT_PAGE_DOWN 15

// ---------------------------------------------------------------------------
// Lifecycle.
// ---------------------------------------------------------------------------
int32_t hemotop_init(void);
void hemotop_shutdown(void);

// ---------------------------------------------------------------------------
// Static info.
// ---------------------------------------------------------------------------
void hemotop_get_static_info(hemotop_static_info_t *out);
const char *hemotop_model_name(void);
const char *hemotop_current_user(void);

// ---------------------------------------------------------------------------
// SoC telemetry.
// ---------------------------------------------------------------------------
// Zero measures since the previous sample. A positive duration waits that long on a
// fresh baseline. Returns 1 for a valid IOReport delta; after a failure the next call
// can measure again. SMC and other sensors are independent.
int32_t hemotop_sample_soc(int32_t duration_ms, hemotop_soc_sample_t *out);
const char *hemotop_power_source(void);

// ---------------------------------------------------------------------------
// CPU / memory / net-disk.
// ---------------------------------------------------------------------------
// Returns -1 until two valid snapshots span at least one CPU tick.
double hemotop_sample_cpu_avg_pct(void);
void hemotop_sample_memory(hemotop_mem_sample_t *out);
void hemotop_sample_net_disk(hemotop_net_disk_sample_t *out);
const char *hemotop_volume_name(int32_t idx);
void hemotop_volume_bytes(int32_t idx, hemotop_volume_bytes_t *out);

// ---------------------------------------------------------------------------
// Processes (snapshot API: sample fills the internal table, getters read it).
// ---------------------------------------------------------------------------
int32_t hemotop_sample_processes(double sys_gpu_pct);
void hemotop_process_get(int32_t idx, hemotop_proc_entry_t *out);
const char *hemotop_process_user(int32_t idx);
const char *hemotop_process_command(int32_t idx);
int32_t hemotop_self_pid(void);

// ---------------------------------------------------------------------------
// Terminal raw mode / input / output / clock.
// ---------------------------------------------------------------------------
int32_t hemotop_tty_enter(void);
void hemotop_tty_leave(void);
int32_t hemotop_tty_size(int32_t *cols, int32_t *rows);
int32_t hemotop_tty_poll_event(int32_t timeout_ms, int32_t *arg);
int32_t hemotop_tty_write(const uint8_t *data, size_t len);
int64_t hemotop_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif // HEMOTOP_MACOS_BRIDGE_H
