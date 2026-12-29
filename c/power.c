// Thermal pressure notifications and cached battery/AC power information.
#include "bridge_internal.h"

#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <notify.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

// ===========================================================================
// Thermal pressure level (notify)
// ===========================================================================

static int g_thermal_token = -1;
static int g_thermal_registered = 0;

void hb_thermal_cleanup(void) {
  if (g_thermal_registered && g_thermal_token != -1) {
    notify_cancel(g_thermal_token);
  }
  g_thermal_token = -1;
  g_thermal_registered = 0;
}

int hb_read_thermal_level(void) {
  if (!g_thermal_registered) {
    int token = -1;
    uint32_t ok = notify_register_check("com.apple.system.thermalpressurelevel", &token);
    g_thermal_registered = (ok == NOTIFY_STATUS_OK);
    g_thermal_token = g_thermal_registered ? token : -1;
  }
  if (g_thermal_token != -1) {
    uint64_t state = 0;
    if (notify_get_state(g_thermal_token, &state) == NOTIFY_STATUS_OK) {
      if (state > 4) return 4;
      return (int)state;
    }
  }
  return -1; // No notification state. Nominal is a valid reading of zero.
}

// ===========================================================================
// Battery / power source (IOKit power sources, read-only)
// ===========================================================================

typedef struct {
  hemotop_power_info_t info;
  uint64_t ns;
  int valid;
} hemotop_power_cache_t;
static hemotop_power_cache_t g_power;

static void read_power_info(hemotop_power_info_t *pi) {
  memset(pi, 0, sizeof(*pi));
  CFTypeRef info = IOPSCopyPowerSourcesInfo();
  if (info != NULL) {
    CFStringRef src = IOPSGetProvidingPowerSourceType(info);
    if (src != NULL) hb_cf_to_cstr(src, pi->power_source, sizeof(pi->power_source));
    CFArrayRef list = IOPSCopyPowerSourcesList(info);
    if (list != NULL) {
      CFIndex n = CFArrayGetCount(list);
      for (CFIndex i = 0; i < n; i++) {
        CFTypeRef ps = IOPSGetPowerSourceDescription(info, CFArrayGetValueAtIndex(list, i));
        if (ps == NULL || CFGetTypeID(ps) != CFDictionaryGetTypeID()) continue;
        CFDictionaryRef d = (CFDictionaryRef)ps;
        CFTypeRef typeRef = CFDictionaryGetValue(d, CFSTR(kIOPSTypeKey));
        int isBat = typeRef != NULL && CFGetTypeID(typeRef) == CFStringGetTypeID() &&
                    CFStringCompare((CFStringRef)typeRef,
                                    CFSTR(kIOPSInternalBatteryType), 0) == kCFCompareEqualTo;
        if (!isBat) continue;
        long long cur = 0, max = 0;
        hb_cfnumber_to_ll(CFDictionaryGetValue(d, CFSTR(kIOPSCurrentCapacityKey)), &cur);
        hb_cfnumber_to_ll(CFDictionaryGetValue(d, CFSTR(kIOPSMaxCapacityKey)), &max);
        pi->has_battery = 1;
        pi->battery_pct = max > 0 ? (int)((cur * 100) / max) : 0;
        CFTypeRef chg = CFDictionaryGetValue(d, CFSTR(kIOPSIsChargingKey));
        if (chg != NULL && CFGetTypeID(chg) == CFBooleanGetTypeID()) {
          pi->battery_charging = CFBooleanGetValue((CFBooleanRef)chg) ? 1 : 0;
        }
        CFStringRef state = (CFStringRef)CFDictionaryGetValue(d, CFSTR(kIOPSPowerSourceStateKey));
        if (state != NULL && CFGetTypeID(state) == CFStringGetTypeID() &&
            pi->power_source[0] == '\0') {
          hb_cf_to_cstr(state, pi->power_source, sizeof(pi->power_source));
        }
        break;
      }
      CFRelease(list);
    }
    CFRelease(info);
  }
  if (pi->power_source[0] == '\0') {
    snprintf(pi->power_source, sizeof(pi->power_source), "AC Power");
  }
  pi->on_ac_power = strcasecmp(pi->power_source, "AC Power") == 0 ? 1 : 0;

  CFMutableDictionaryRef match = IOServiceMatching("AppleSmartBattery");
  io_service_t bat = match ? IOServiceGetMatchingService(kIOMainPortDefault, match) : 0;
  if (bat != 0) {
    CFTypeRef ext = IORegistryEntryCreateCFProperty(bat, CFSTR("ExternalConnected"),
                                                    kCFAllocatorDefault, 0);
    if (ext != NULL) {
      if (CFGetTypeID(ext) == CFBooleanGetTypeID() &&
          CFBooleanGetValue((CFBooleanRef)ext)) {
        pi->on_ac_power = 1;
      }
      CFRelease(ext);
    }
    CFTypeRef adapter = IORegistryEntryCreateCFProperty(bat, CFSTR("AdapterDetails"),
                                                        kCFAllocatorDefault, 0);
    if (adapter != NULL) {
      if (CFGetTypeID(adapter) == CFDictionaryGetTypeID()) {
        long long w = 0;
        if (hb_cfnumber_to_ll(CFDictionaryGetValue((CFDictionaryRef)adapter, CFSTR("Watts")), &w)) {
          pi->adapter_watts = (int)w;
        }
      }
      CFRelease(adapter);
    }
    if (pi->has_battery) {
      long long amp = 0, volt = 0;
      CFTypeRef ampRef = IORegistryEntryCreateCFProperty(bat, CFSTR("Amperage"),
                                                         kCFAllocatorDefault, 0);
      CFTypeRef voltRef = IORegistryEntryCreateCFProperty(bat, CFSTR("Voltage"),
                                                          kCFAllocatorDefault, 0);
      hb_cfnumber_to_ll(ampRef, &amp);
      hb_cfnumber_to_ll(voltRef, &volt);
      if (ampRef != NULL) CFRelease(ampRef);
      if (voltRef != NULL) CFRelease(voltRef);
      pi->battery_power_w = (double)(amp * volt) / 1e6;
    }
    IOObjectRelease(bat);
  }
}

void hb_refresh_power_info(int force) {
  uint64_t now = hb_monotonic_ns();
  // Desktops without a battery rarely change power source: back off to 30 s.
  uint64_t ttl = (g_power.valid && g_power.info.has_battery == 0)
                     ? 30000000000ULL
                     : 5000000000ULL;
  if (!force && g_power.valid && (now - g_power.ns) < ttl) return;
  read_power_info(&g_power.info);
  g_power.ns = now;
  g_power.valid = 1;
}

const char *hemotop_power_source(void) {
  hb_refresh_power_info(0);
  return g_power.info.power_source;
}

const hemotop_power_info_t *hb_power_info(void) { return &g_power.info; }

void hb_power_reset(void) { memset(&g_power, 0, sizeof(g_power)); }
