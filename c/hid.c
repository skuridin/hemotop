// Read-only HID temperature service discovery and fallback readings.
#include "bridge_internal.h"

#include <dlfcn.h>
#include <string.h>

// ===========================================================================
// HID temperature sensors (private APIs via dlsym)
// ===========================================================================

typedef void *hemotop_hid_client_t;
typedef void *hemotop_hid_service_t;
typedef void *hemotop_hid_event_t;
typedef hemotop_hid_client_t (*hid_create_fn)(CFAllocatorRef);
typedef int (*hid_set_matching_fn)(hemotop_hid_client_t, CFDictionaryRef);
typedef CFArrayRef (*hid_copy_services_fn)(hemotop_hid_client_t);
typedef CFTypeRef (*hid_svc_copy_prop_fn)(hemotop_hid_service_t, CFStringRef);
typedef hemotop_hid_event_t (*hid_svc_copy_event_fn)(hemotop_hid_service_t, int64_t,
                                                    int32_t, int64_t);
typedef double (*hid_event_get_float_fn)(hemotop_hid_event_t, int64_t);

#define HEMOTOP_HID_CLASS_MAX 128
typedef struct {
  hemotop_hid_service_t svc;
  uint8_t kind;      // 1=eACC, 2=sACC, 3=pACC/mACC, 4=GPU, 0=none
  uint8_t cpu_hint;  // PMU tdie / pACC / eACC (SMC fallback)
  uint8_t gpu_hint;  // GPU product (SMC fallback)
} hid_classified_t;

typedef struct {
  int resolved;
  hid_create_fn create;
  hid_set_matching_fn set_matching;
  hid_copy_services_fn copy_services;
  hid_svc_copy_prop_fn svc_copy_prop;
  hid_svc_copy_event_fn svc_copy_event;
  hid_event_get_float_fn event_get_float;
  hemotop_hid_client_t client;
  CFDictionaryRef matching;
  CFArrayRef services;
  hid_classified_t cls[HEMOTOP_HID_CLASS_MAX];
  int class_count;
  int class_core_count;
  uint64_t class_ns;
} hemotop_hid_state_t;
static hemotop_hid_state_t g_hid;
static const uint64_t HID_CLASS_TTL_NS = 30000000000ULL;
#define HEMOTOP_HID_PAGE_TEMP 0xff00
#define HEMOTOP_HID_USAGE_TEMP 0x0005
#define HEMOTOP_HID_EVENT_TEMP 15

static int hid_resolve(void) {
  if (g_hid.resolved) return (g_hid.create != NULL) ? 1 : 0;
  g_hid.resolved = 1;
  g_hid.create = (hid_create_fn)dlsym(RTLD_DEFAULT, "IOHIDEventSystemClientCreate");
  g_hid.set_matching =
      (hid_set_matching_fn)dlsym(RTLD_DEFAULT, "IOHIDEventSystemClientSetMatching");
  g_hid.copy_services = (hid_copy_services_fn)dlsym(
      RTLD_DEFAULT, "IOHIDEventSystemClientCopyServices");
  g_hid.svc_copy_prop = (hid_svc_copy_prop_fn)dlsym(
      RTLD_DEFAULT, "IOHIDServiceClientCopyProperty");
  g_hid.svc_copy_event = (hid_svc_copy_event_fn)dlsym(
      RTLD_DEFAULT, "IOHIDServiceClientCopyEvent");
  g_hid.event_get_float = (hid_event_get_float_fn)dlsym(
      RTLD_DEFAULT, "IOHIDEventGetFloatValue");
  if (g_hid.create == NULL || g_hid.copy_services == NULL ||
      g_hid.svc_copy_prop == NULL || g_hid.svc_copy_event == NULL || g_hid.event_get_float == NULL) {
    g_hid.create = NULL;
    return 0;
  }
  return 1;
}

static hemotop_hid_client_t hid_client(void) {
  if (!hid_resolve()) return NULL;
  if (g_hid.client != NULL) return g_hid.client;
  g_hid.client = g_hid.create(kCFAllocatorDefault);
  if (g_hid.client == NULL) return NULL;
  // Configure the matching dictionary once, on client creation only.
  if (g_hid.matching == NULL && g_hid.set_matching != NULL) {
    const void *keys[2] = {CFSTR("PrimaryUsagePage"), CFSTR("PrimaryUsage")};
    int page = HEMOTOP_HID_PAGE_TEMP;
    int usage = HEMOTOP_HID_USAGE_TEMP;
    CFNumberRef pageNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &page);
    CFNumberRef usageNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &usage);
    if (pageNum != NULL && usageNum != NULL) {
      const void *values[2] = {pageNum, usageNum};
      g_hid.matching = CFDictionaryCreate(
          kCFAllocatorDefault, keys, values, 2,
          &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    if (pageNum != NULL) CFRelease(pageNum);
    if (usageNum != NULL) CFRelease(usageNum);
  }
  if (g_hid.matching != NULL) {
    g_hid.set_matching(g_hid.client, g_hid.matching);
  }
  return g_hid.client;
}

// The service array owns every borrowed pointer in the classification cache.
// Keep the previous array and classification together if refresh fails.
static void hid_classify_refresh(void) {
  uint64_t now = hb_monotonic_ns();
  if (g_hid.class_ns != 0 && (now - g_hid.class_ns) < HID_CLASS_TTL_NS) return;
  g_hid.class_ns = now;
  hemotop_hid_client_t client = hid_client();
  if (!client) return;
  CFArrayRef services = g_hid.copy_services(client);
  if (!services) return;
  if (g_hid.services) CFRelease(g_hid.services);
  g_hid.services = services;
  g_hid.class_count = 0;
  g_hid.class_core_count = 0;
  CFIndex n = CFArrayGetCount(services);
  for (CFIndex i = 0; i < n && g_hid.class_count < HEMOTOP_HID_CLASS_MAX; i++) {
    hemotop_hid_service_t svc =
        (hemotop_hid_service_t)(uintptr_t)CFArrayGetValueAtIndex(services, i);
    if (svc == NULL) continue;
    CFTypeRef prodRef = g_hid.svc_copy_prop(svc, CFSTR("Product"));
    if (prodRef == NULL) continue;
    char product[256];
    product[0] = '\0';
    if (CFGetTypeID(prodRef) == CFStringGetTypeID())
      hb_cf_to_cstr(prodRef, product, sizeof(product));
    CFRelease(prodRef);
    uint8_t kind = 0;
    if (strstr(product, "eACC") != NULL) kind = 1;
    else if (strstr(product, "sACC") != NULL) kind = 2;
    else if (strstr(product, "pACC") != NULL || strstr(product, "mACC") != NULL)
      kind = 3;
    else if (strstr(product, "GPU") != NULL) kind = 4;
    uint8_t cpuHint = (strstr(product, "PMU tdie") != NULL ||
                       strstr(product, "pACC") != NULL ||
                       strstr(product, "eACC") != NULL)
                          ? 1
                          : 0;
    uint8_t gpuHint = (strstr(product, "GPU") != NULL) ? 1 : 0;
    if (kind == 0 && !cpuHint && !gpuHint) continue;
    hid_classified_t *e = &g_hid.cls[g_hid.class_count++];
    e->svc = svc;
    e->kind = kind;
    e->cpu_hint = cpuHint;
    e->gpu_hint = gpuHint;
    if (kind != 0) g_hid.class_core_count++;
  }
}

void hb_hid_cleanup(void) {
  if (g_hid.services) CFRelease(g_hid.services);
  if (g_hid.matching) CFRelease(g_hid.matching);
  if (g_hid.client) CFRelease((CFTypeRef)g_hid.client);
  memset(&g_hid, 0, sizeof(g_hid));
}

static int hid_read_temp(hemotop_hid_service_t svc, double *outTemp) {
  hemotop_hid_event_t ev =
      g_hid.svc_copy_event(svc, HEMOTOP_HID_EVENT_TEMP, 0, 0);
  if (ev == NULL) return 0;
  double t = g_hid.event_get_float(ev, (int64_t)HEMOTOP_HID_EVENT_TEMP << 16);
  CFRelease((CFTypeRef)ev);
  if (!(t > 10.0) || t > 150.0) return 0;
  *outTemp = t;
  return 1;
}

// Per-core HID temperature summary (products containing eACC/sACC/pACC/mACC/GPU).
typedef struct {
  double e_sum, p_sum, s_sum, gpu_sum;
  int e_count, p_count, s_count, gpu_count;
} hid_temp_summary_t;

static void read_hid_core_temps(hid_temp_summary_t *hs) {
  memset(hs, 0, sizeof(*hs));
  hid_classify_refresh();

  if (g_hid.class_core_count == 0) return;
  for (int i = 0; i < g_hid.class_count; i++) {
    const hid_classified_t *e = &g_hid.cls[i];
    if (e->kind == 0) continue;
    double t = 0;
    if (!hid_read_temp(e->svc, &t)) continue;
    if (e->kind == 1) {
      hs->e_sum += t;
      hs->e_count++;
    } else if (e->kind == 2) {
      hs->s_sum += t;
      hs->s_count++;
    } else if (e->kind == 3) {
      hs->p_sum += t;
      hs->p_count++;
    } else if (e->kind == 4) {
      hs->gpu_sum += t;
      hs->gpu_count++;
    }
  }
}

void hb_hid_fill_missing_temps(double *cpu, double *gpu) {
  if (*cpu > 0 && *gpu > 0) return;
  hid_classify_refresh();
  for (int i = 0; i < g_hid.class_count; i++) {
    const hid_classified_t *e = &g_hid.cls[i];
    double t;
    if (*cpu == 0 && e->cpu_hint && hid_read_temp(e->svc, &t)) *cpu = t;
    if (*gpu == 0 && e->gpu_hint && hid_read_temp(e->svc, &t)) *gpu = t;
    if (*cpu > 0 && *gpu > 0) break;
  }
}

void hb_hid_core_temps(double *outCpu, double *outGpu) {
  hid_temp_summary_t hs;
  read_hid_core_temps(&hs);
  int useE = (hb_hw.e_cores > 0 && hs.e_count >= hb_hw.e_cores);
  int useP = (hb_hw.p_cores > 0 && hs.p_count >= hb_hw.p_cores);
  int useS = (hb_hw.s_cores > 0 && hs.s_count >= hb_hw.s_cores);
  int useGpu = (hs.gpu_count > 0);
  double cpuSum = 0.0;
  int cpuCnt = 0;
  if (useE) {
    cpuSum += hs.e_sum;
    cpuCnt += hs.e_count;
  }
  if (useP) {
    cpuSum += hs.p_sum;
    cpuCnt += hs.p_count;
  }
  if (useS) {
    cpuSum += hs.s_sum;
    cpuCnt += hs.s_count;
  }
  *outCpu = cpuCnt > 0 ? cpuSum / cpuCnt : 0.0;
  *outGpu = useGpu ? hs.gpu_sum / hs.gpu_count : 0.0;
}
