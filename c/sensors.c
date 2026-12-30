// Read-only SMC power, temperatures and fans.
#include "bridge_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

// ===========================================================================
// SMC (read-only)
// ===========================================================================

#define HEMOTOP_KERNEL_INDEX_SMC 2
#define HEMOTOP_SMC_CMD_READ_BYTES 5
#define HEMOTOP_SMC_CMD_READ_INDEX 8
#define HEMOTOP_SMC_CMD_READ_KEYINFO 9

typedef struct {
  uint8_t major;
  uint8_t minor;
  uint8_t build;
  uint8_t reserved[1];
  uint16_t release;
} hemotop_smc_vers_t;

typedef struct {
  uint16_t version;
  uint16_t length;
  uint32_t cpuPLimit;
  uint32_t gpuPLimit;
  uint32_t memPLimit;
} hemotop_smc_plimit_t;

typedef struct {
  uint32_t dataSize;
  uint32_t dataType;
  uint8_t dataAttributes;
} hemotop_smc_keyinfo_t;

typedef struct {
  uint32_t key;
  hemotop_smc_vers_t vers;
  hemotop_smc_plimit_t pLimitData;
  hemotop_smc_keyinfo_t keyInfo;
  uint8_t result;
  uint8_t status;
  uint8_t data8;
  uint32_t data32;
  uint8_t bytes[32];
} hemotop_smc_keydata_t;

_Static_assert(sizeof(hemotop_smc_keydata_t) == 80, "SMCKeyData_t size");
_Static_assert(offsetof(hemotop_smc_keydata_t, data32) == 44, "data32 offset");
_Static_assert(offsetof(hemotop_smc_keydata_t, bytes) == 48, "bytes offset");

#define HEMOTOP_SMC_CACHE_SIZE 512
#define HEMOTOP_SMC_CACHE_MASK (HEMOTOP_SMC_CACHE_SIZE - 1)
typedef struct {
  uint32_t key;
  hemotop_smc_keyinfo_t info;
  uint8_t valid;
} hemotop_smc_cache_entry_t;
#define HEMOTOP_MAX_TEMP_KEYS 64
typedef struct {
  hemotop_smc_cache_entry_t cache[HEMOTOP_SMC_CACHE_SIZE];
  io_connect_t conn;
  int dram_key_count;
  int fan_count_cache;
  int fan_min[8];
  char cpu_temp_keys[HEMOTOP_MAX_TEMP_KEYS][5];
  int cpu_temp_key_count;
  char gpu_temp_keys[HEMOTOP_MAX_TEMP_KEYS][5];
  int gpu_temp_key_count;
  int temp_keys_loaded;
  uint64_t last_soc_temp_ns;
  double cached_cpu_temp;
  double cached_gpu_temp;
} hemotop_smc_state_t;
static hemotop_smc_state_t g_smc = {.dram_key_count = -1, .fan_count_cache = -1};

static uint32_t smc_fourcc(const char *v) {
  return ((uint32_t)(uint8_t)v[0] << 24) | ((uint32_t)(uint8_t)v[1] << 16) |
         ((uint32_t)(uint8_t)v[2] << 8) | (uint32_t)(uint8_t)v[3];
}

static int smc_is_type(uint32_t dataType, const char *type) {
  return dataType == smc_fourcc(type);
}

// Decodes the trailing hex fraction digit of fpXY / spXY SMC types
// (0..16), or -1 when it is not a hex digit.
static int smc_frac_digit(uint32_t dataType) {
  uint32_t c3 = dataType & 0xff;
  if (c3 >= '0' && c3 <= '9') return (int)c3 - '0';
  if (c3 >= 'a' && c3 <= 'f') return (int)c3 - 'a' + 10;
  if (c3 >= 'A' && c3 <= 'F') return (int)c3 - 'A' + 10;
  return -1;
}

static int smc_type_is_scaled(uint32_t dataType) {
  uint32_t t0 = (dataType >> 24) & 0xff;
  uint32_t t1 = (dataType >> 16) & 0xff;
  uint32_t t3 = dataType & 0xff;
  if (t0 == 'f' && t1 == 'l' && ((dataType >> 8) & 0xff) == 't' &&
      t3 == ' ') {
    return 1;
  }
  if (t1 != 'p' || (t0 != 'f' && t0 != 's')) return 0;
  int frac = smc_frac_digit(dataType);
  return frac >= 0 && frac <= 16;
}

static void smc_cache_clear(void) { memset(g_smc.cache, 0, sizeof(g_smc.cache)); }

static int smc_cache_lookup(uint32_t key, hemotop_smc_keyinfo_t *out) {
  uint32_t slot = (key * 2654435761u) & HEMOTOP_SMC_CACHE_MASK;
  for (uint32_t i = 0; i < 8; i++) {
    hemotop_smc_cache_entry_t *e = &g_smc.cache[(slot + i) & HEMOTOP_SMC_CACHE_MASK];
    if (!e->valid) return 0;
    if (e->key == key) {
      *out = e->info;
      return 1;
    }
  }
  return 0;
}

static void smc_cache_store(uint32_t key, const hemotop_smc_keyinfo_t *info) {
  uint32_t slot = (key * 2654435761u) & HEMOTOP_SMC_CACHE_MASK;
  for (uint32_t i = 0; i < 8; i++) {
    hemotop_smc_cache_entry_t *e = &g_smc.cache[(slot + i) & HEMOTOP_SMC_CACHE_MASK];
    if (!e->valid || e->key == key) {
      e->key = key;
      e->info = *info;
      e->valid = 1;
      return;
    }
  }
  g_smc.cache[slot].key = key;
  g_smc.cache[slot].info = *info;
  g_smc.cache[slot].valid = 1;
}

// Opens the first AppleSMC service that accepts IOServiceOpen (the
// AppleSMCKeysEndpoint service on Apple Silicon).
static io_connect_t smc_open(void) {
  io_iterator_t iterator = 0;
  CFMutableDictionaryRef match = IOServiceMatching("AppleSMC");
  if (match == NULL) return 0;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iterator) !=
      kIOReturnSuccess) {
    return 0;
  }
  io_connect_t conn = 0;
  io_object_t device;
  while ((device = IOIteratorNext(iterator)) != 0) {
    if (conn == 0) {
      io_connect_t c = 0;
      if (IOServiceOpen(device, mach_task_self(), 0, &c) == kIOReturnSuccess) {
        conn = c;
      }
    }
    IOObjectRelease(device);
  }
  IOObjectRelease(iterator);
  return conn;
}

static kern_return_t smc_call(io_connect_t conn, int index,
                              hemotop_smc_keydata_t *in,
                              hemotop_smc_keydata_t *out) {
  size_t outSize = sizeof(*out);
  memset(out, 0, sizeof(*out));
  return IOConnectCallStructMethod(conn, (uint32_t)index, in, sizeof(*in), out,
                                   &outSize);
}

static kern_return_t smc_call_checked(io_connect_t conn, int index,
                                      hemotop_smc_keydata_t *in,
                                      hemotop_smc_keydata_t *out) {
  kern_return_t kr = smc_call(conn, index, in, out);
  if (kr != kIOReturnSuccess) return kr;
  if (out->result != 0) return kIOReturnError;
  return kIOReturnSuccess;
}

static kern_return_t smc_get_key_info(io_connect_t conn, const char *key,
                                      hemotop_smc_keyinfo_t *keyInfo) {
  if (conn == 0 || key == NULL) return kIOReturnError;
  uint32_t fourcc = smc_fourcc(key);
  if (smc_cache_lookup(fourcc, keyInfo)) return kIOReturnSuccess;

  hemotop_smc_keydata_t in;
  hemotop_smc_keydata_t out;
  memset(&in, 0, sizeof(in));
  in.key = fourcc;
  in.data8 = HEMOTOP_SMC_CMD_READ_KEYINFO;
  kern_return_t kr = smc_call_checked(conn, HEMOTOP_KERNEL_INDEX_SMC, &in, &out);
  if (kr != kIOReturnSuccess) return kr;
  *keyInfo = out.keyInfo;
  smc_cache_store(fourcc, keyInfo);
  return kIOReturnSuccess;
}

static kern_return_t smc_read_key(io_connect_t conn, const char *key,
                                  hemotop_smc_keydata_t *val) {
  if (conn == 0 || key == NULL || val == NULL) return kIOReturnError;
  hemotop_smc_keyinfo_t keyInfo;
  kern_return_t kr = smc_get_key_info(conn, key, &keyInfo);
  if (kr != kIOReturnSuccess) return kr;

  memset(val, 0, sizeof(*val));
  val->keyInfo = keyInfo;

  hemotop_smc_keydata_t in;
  hemotop_smc_keydata_t out;
  memset(&in, 0, sizeof(in));
  in.key = smc_fourcc(key);
  in.keyInfo.dataSize = keyInfo.dataSize;
  in.data8 = HEMOTOP_SMC_CMD_READ_BYTES;
  kr = smc_call_checked(conn, HEMOTOP_KERNEL_INDEX_SMC, &in, &out);
  if (kr != kIOReturnSuccess) return kr;
  memcpy(val->bytes, out.bytes, sizeof(val->bytes));
  return kIOReturnSuccess;
}

// Decode flt / ui8 / ui16 / ui32 / si8 / si16 / fpXY / spXY. Returns NAN when
// the key could not be read or decoded.
static double smc_get_float(io_connect_t conn, const char *key) {
  hemotop_smc_keydata_t val;
  if (smc_read_key(conn, key, &val) != kIOReturnSuccess) return NAN;
  uint32_t type = val.keyInfo.dataType;
  uint32_t size = val.keyInfo.dataSize;
  const uint8_t *b = val.bytes;

  if (smc_is_type(type, "flt ") && size >= 4) {
    float f = 0;
    memcpy(&f, b, sizeof(f));
    return (double)f;
  }
  if (smc_is_type(type, "ui8 ") && size >= 1) return (double)b[0];
  if (smc_is_type(type, "ui16") && size >= 2)
    return (double)(((uint32_t)b[0] << 8) | b[1]);
  if (smc_is_type(type, "ui32") && size >= 4)
    return (double)(((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                    ((uint32_t)b[2] << 8) | b[3]);
  if (smc_is_type(type, "si8 ") && size >= 1) return (double)(int8_t)b[0];
  if (smc_is_type(type, "si16") && size >= 2)
    return (double)(int16_t)(((uint32_t)b[0] << 8) | b[1]);

  uint8_t c0 = (uint8_t)((type >> 24) & 0xff);
  uint8_t c1 = (uint8_t)((type >> 16) & 0xff);
  if (c1 == 'p' && (c0 == 'f' || c0 == 's') && size >= 2) {
    int frac = smc_frac_digit(type);
    if (frac >= 0 && frac <= 16) {
      uint32_t raw = ((uint32_t)b[0] << 8) | b[1];
      double v = (c0 == 's') ? (double)(int16_t)raw : (double)raw;
      return v / (double)(1u << frac);
    }
  }
  return NAN;
}

static int smc_key_type_is_scaled(io_connect_t conn, const char *key) {
  hemotop_smc_keyinfo_t keyInfo;
  if (conn == 0) return 0;
  if (smc_get_key_info(conn, key, &keyInfo) != kIOReturnSuccess) return 0;
  return smc_type_is_scaled(keyInfo.dataType);
}

static int smc_get_key_count(io_connect_t conn) {
  hemotop_smc_keydata_t val;
  if (smc_read_key(conn, "#KEY", &val) != kIOReturnSuccess ||
      val.keyInfo.dataSize < 4)
    return 0;
  return (int)(((uint32_t)val.bytes[0] << 24) | ((uint32_t)val.bytes[1] << 16) |
               ((uint32_t)val.bytes[2] << 8) | val.bytes[3]);
}

static kern_return_t smc_get_key_from_index(io_connect_t conn, int index,
                                            char *outputKey) {
  hemotop_smc_keydata_t in;
  hemotop_smc_keydata_t out;
  memset(&in, 0, sizeof(in));
  in.data8 = HEMOTOP_SMC_CMD_READ_INDEX;
  in.data32 = (uint32_t)index;
  kern_return_t kr = smc_call_checked(conn, HEMOTOP_KERNEL_INDEX_SMC, &in, &out);
  if (kr != kIOReturnSuccess) return kr;
  uint32_t key = out.key;
  outputKey[0] = (char)((key >> 24) & 0xff);
  outputKey[1] = (char)((key >> 16) & 0xff);
  outputKey[2] = (char)((key >> 8) & 0xff);
  outputKey[3] = (char)(key & 0xff);
  outputKey[4] = '\0';
  return kIOReturnSuccess;
}

void hb_smc_ensure(void) {
  if (g_smc.conn == 0) {
    smc_cache_clear();
    g_smc.conn = smc_open();
  }
}

int hb_smc_is_open(void) { return g_smc.conn != 0; }

// Whole-machine power via SMC: PSTR (System Total, laptops), PDTR (DC-In
// total), PD0R (DC-In rail). First key reading > 0 and <= 1000 W wins.
double hb_smc_read_system_power(void) {
  static const char *keys[] = {"PSTR", "PDTR", "PD0R"};
  if (g_smc.conn == 0) return 0.0;
  for (int scaledOnly = 1; scaledOnly >= 0; scaledOnly--) {
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
      if (scaledOnly && !smc_key_type_is_scaled(g_smc.conn, keys[i])) continue;
      double w = smc_get_float(g_smc.conn, keys[i]);
      if (w > 0.0 && w <= 1000.0) return w;
    }
  }
  return 0.0;
}

// DRAM power fallback via SMC PZD1..PZD8 (one per die).
double hb_smc_read_dram_power(void) {
  char key[8];
  if (g_smc.conn == 0) return 0.0;
  if (g_smc.dram_key_count < 0) {
    g_smc.dram_key_count = 0;
    for (int i = 1; i <= 8; i++) {
      hemotop_smc_keydata_t val;
      snprintf(key, sizeof(key), "PZD%d", i);
      if (smc_read_key(g_smc.conn, key, &val) != kIOReturnSuccess) break;
      g_smc.dram_key_count = i;
    }
  }
  double watts = 0.0;
  for (int i = 1; i <= g_smc.dram_key_count; i++) {
    snprintf(key, sizeof(key), "PZD%d", i);
    if (!smc_key_type_is_scaled(g_smc.conn, key)) continue;
    double w = smc_get_float(g_smc.conn, key);
    if (w > 0.0 && w <= 1000.0) watts += w;
  }
  return watts;
}

// SMC temperature keys: Tp*/Tm* when both Super and Performance cores exist
// (M6: no Tm keys, falls back to Te*/Ts* if no Tp keys are present); Tg* GPU.

void hb_smc_load_temp_keys(void) {
  if (g_smc.temp_keys_loaded) return;
  g_smc.cpu_temp_key_count = 0;
  g_smc.gpu_temp_key_count = 0;
  if (g_smc.conn == 0) return;
  int totalKeys = smc_get_key_count(g_smc.conn);
  if (totalKeys <= 0 || totalKeys > 100000) return;
  int hasSuperAndPerf = (hb_hw.s_cores > 0 && hb_hw.p_cores > 0);
  enum { HEMOTOP_TEMP_CAND_MAX = 256 };
  char candKeys[HEMOTOP_TEMP_CAND_MAX][5];
  char candKind[HEMOTOP_TEMP_CAND_MAX];
  int candCount = 0;
  int tpCount = 0;
  // Single pass over the SMC key table (halves init SMC round trips).
  for (int i = 0; i < totalKeys; i++) {
    char key[5];
    if (smc_get_key_from_index(g_smc.conn, i, key) != kIOReturnSuccess) continue;
    if (key[0] != 'T') continue;
    hemotop_smc_keyinfo_t info;
    if (smc_get_key_info(g_smc.conn, key, &info) != kIOReturnSuccess) continue;
    if (info.dataType != smc_fourcc("flt ")) continue;
    if (key[1] == 'p') tpCount++;
    if (candCount < HEMOTOP_TEMP_CAND_MAX) {
      memcpy(candKeys[candCount], key, 5);
      candKind[candCount] = key[1];
      candCount++;
    }
  }
  int usePm = hasSuperAndPerf && tpCount > 0;
  int cpuIdx[HEMOTOP_MAX_TEMP_KEYS];
  int gpuIdx[HEMOTOP_MAX_TEMP_KEYS];
  int cpuTotal = 0, gpuTotal = 0;
  for (int c = 0; c < candCount; c++) {
    char k1 = candKind[c];
    int isCpu;
    if (usePm) {
      isCpu = (k1 == 'p' || k1 == 'm' || (k1 == 'e' && hb_hw.e_cores > 0));
    } else {
      isCpu = (k1 == 'p' || k1 == 'e' || k1 == 'f' ||
               (k1 == 's' && hb_hw.s_cores > 0));
    }
    if (isCpu && cpuTotal < HEMOTOP_MAX_TEMP_KEYS) cpuIdx[cpuTotal++] = c;
    if (k1 == 'g' && gpuTotal < HEMOTOP_MAX_TEMP_KEYS) gpuIdx[gpuTotal++] = c;
  }
  // Cap the polling subset to 6 representative CPU keys + 4 GPU keys (10 SMC
  // reads instead of 39) to eliminate the multi-ms SMC stall while keeping
  // accurate integer-degree averages.
  int cpuWant = cpuTotal < 6 ? cpuTotal : 6;
  for (int i = 0; i < cpuWant; i++) {
    int pick = (int)((long long)i * cpuTotal / cpuWant);
    if (pick >= cpuTotal) pick = cpuTotal - 1;
    memcpy(g_smc.cpu_temp_keys[g_smc.cpu_temp_key_count++], candKeys[cpuIdx[pick]], 5);
  }
  int gpuWant = gpuTotal < 4 ? gpuTotal : 4;
  for (int i = 0; i < gpuWant; i++) {
    int pick = (int)((long long)i * gpuTotal / gpuWant);
    if (pick >= gpuTotal) pick = gpuTotal - 1;
    memcpy(g_smc.gpu_temp_keys[g_smc.gpu_temp_key_count++], candKeys[gpuIdx[pick]], 5);
  }
  g_smc.temp_keys_loaded = 1;
}

// SMC Tp*/Tg* average with HID fallback (PMU tdie / pACC / eACC for CPU, GPU
// product for GPU), cached for 4.0 s.
static void read_cached_temps(double *outCpu, double *outGpu) {
  uint64_t now = hb_monotonic_ns();
  if (g_smc.last_soc_temp_ns != 0 && (now - g_smc.last_soc_temp_ns) < 4000000000ULL) {
    if (outCpu != NULL) *outCpu = g_smc.cached_cpu_temp;
    if (outGpu != NULL) *outGpu = g_smc.cached_gpu_temp;
    return;
  }
  double cpuSum = 0.0, gpuSum = 0.0;
  int cpuCount = 0, gpuCount = 0;
  if (g_smc.conn != 0) {
    if (!g_smc.temp_keys_loaded) hb_smc_load_temp_keys();
    for (int i = 0; i < g_smc.cpu_temp_key_count; i++) {
      double v = smc_get_float(g_smc.conn, g_smc.cpu_temp_keys[i]);
      if (v > 10.0) {
        cpuSum += v;
        cpuCount++;
      }
    }
    for (int i = 0; i < g_smc.gpu_temp_key_count; i++) {
      double v = smc_get_float(g_smc.conn, g_smc.gpu_temp_keys[i]);
      if (v > 10.0) {
        gpuSum += v;
        gpuCount++;
      }
    }
  }
  g_smc.cached_cpu_temp = cpuCount > 0 ? cpuSum / cpuCount : 0.0;
  g_smc.cached_gpu_temp = gpuCount > 0 ? gpuSum / gpuCount : 0.0;
  hb_hid_fill_missing_temps(&g_smc.cached_cpu_temp, &g_smc.cached_gpu_temp);
  g_smc.last_soc_temp_ns = now;
  if (outCpu != NULL) *outCpu = g_smc.cached_cpu_temp;
  if (outGpu != NULL) *outGpu = g_smc.cached_gpu_temp;
}

void hb_compute_temps(double *cpu, double *gpu) {
  hb_hid_core_temps(cpu, gpu);
  if (*cpu > 0 && *gpu > 0) return;
  double fc, fg;
  read_cached_temps(&fc, &fg);
  if (*cpu == 0) *cpu = fc;
  if (*gpu == 0) *gpu = fg;
}

// ===========================================================================
// Fans (SMC read-only)
// ===========================================================================

int hb_read_fan_info(int *count_out, int *rpms, int *readable, int max) {
  *count_out = 0;
  if (g_smc.conn == 0) return 0;
  int fanCount = g_smc.fan_count_cache;
  if (fanCount < 0) {
    hemotop_smc_keydata_t val;
    if (smc_read_key(g_smc.conn, "FNum", &val) != kIOReturnSuccess) return 0;
    fanCount = (int)val.bytes[0];
    if (fanCount > 8) fanCount = 8;
    for (int i = 0; i < fanCount; i++) {
      char key[8];
      snprintf(key, sizeof(key), "F%dMn", i);
      double mn = smc_get_float(g_smc.conn, key);
      g_smc.fan_min[i] = isnan(mn) ? 0 : (int)mn;
    }
    g_smc.fan_count_cache = fanCount;
  }
  *count_out = fanCount;
  for (int i = 0; i < fanCount && i < max; i++) {
    char key[8];
    snprintf(key, sizeof(key), "F%dAc", i);
    double v = smc_get_float(g_smc.conn, key);
    int rpm = isnan(v) ? 0 : (int)v;
    rpms[i] = rpm;
    // A MacBook stops its fans when idle, so zero is a reading there. A desktop
    // keeps them turning: zero below the minimum is a missing tachometer (seen
    // on M2 Ultra).
    int zero_ok = hb_power_info()->has_battery || g_smc.fan_min[i] <= 0;
    readable[i] = rpm > 0 || (!isnan(v) && zero_ok);
  }
  return fanCount;
}

void hb_smc_cleanup(void) {
  if (g_smc.conn != 0) IOServiceClose(g_smc.conn);
  memset(&g_smc, 0, sizeof(g_smc));
  g_smc.fan_count_cache = -1;
  g_smc.dram_key_count = -1;
}
