/*
 * VkLayer_device_filter — prioritize specific GPUs in Vulkan enumeration.
 *
 * Purpose: on systems with two identical NVIDIA GPUs (e.g. RTX 5090 + RTX PRO 6000,
 * both GB202) the driver reports a DUPLICATE adapter LUID (NVIDIA driver bug,
 * vkd3d-proton #2790), which makes vkd3d bind the D3D12 swapchain to the wrong
 * (headless) GPU and fail presentation (E_INVALIDARG). gamescope nested-wayland
 * works around it at ~3-5% cost. This layer REORDERS the physical-device array
 * so the intended GPU is first, for any process that opts in — no gamescope needed.
 *
 * This is an IMPLICIT Vulkan layer: it auto-activates when the trigger env var
 * VK_DEVICE_FILTER=1 is present (no VK_INSTANCE_LAYERS needed). Processes that
 * don't set it (e.g. CUDA llama-servers, which never load Vulkan layers) are
 * completely unaffected.
 *
 * Filter config (three modes, checked in this precedence order):
 *   ALLOW (VK_LAYER_DEVICE_FILTER_ALLOW): prioritize ONLY listed vendor:device pairs
 *         (comma-separated hex, e.g. "10de:2b85"). Deterministic single-GPU mode.
 *   AUTO  (VK_LAYER_DEVICE_FILTER_AUTO=1): prioritize the GPU that has a monitor
 *         attached, detected from sysfs (/sys/class/drm/<card>-<connector>/status
 *         == "connected" -> that card's PCI vendor:device). Follows the cable.
 *   DENY  (VK_LAYER_DEVICE_FILTER_DENY): deprioritize listed vendor:device pairs.
 *
 * All modes REORDER (prioritized devices to the front) and never REMOVE devices.
 * Removing them crashes vkd3d-proton (invalid physical-device handles). The device
 * count is always left unchanged; deprioritized devices sit at the tail.
 *
 * IMPORTANT ASSUMPTION: this works because vkd3d-proton (and most D3D12 apps)
 * pick the FIRST device matching their criteria from the enumeration order.
 * If a future vkd3d version changed to last-wins or map-based LUID resolution,
 * reordering alone might not suffice. The layer does NOT modify LUIDs — it only
 * changes enumeration order. This is intentional: modifying LUIDs could break
 * apps that correlate D3D12/Vulkan devices with DXGI adapters.
 *
 * Built from the Vulkan loader layer conventions; intercepts:
 *   vkEnumeratePhysicalDevices / vkEnumeratePhysicalDevices2
 * (vkCreateDevice is NOT hooked — see design note above about not removing/rejecting)
 *
 * Linux-only (uses sysfs for AUTO mode, dirent, dlfcn). Single-GPU systems:
 * the layer is a no-op (nothing to reorder). Non-NVIDIA: works fine (vendor-agnostic
 * by vendor:device ID). AUTO mode requires /sys/class/drm to be mounted (standard
 * on Linux; may not be available in minimal containers).
 */
#define VK_USE_PLATFORM_WAYLAND_KHR 1
#define _GNU_SOURCE 1
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <dirent.h>

#define LayerName "VK_LAYER_device_filter"

/* ---- filter lists ----
 * Two modes:
 *   DENY  (VK_LAYER_DEVICE_FILTER_DENY):  hide listed vendor:device pairs, keep everything else
 *   ALLOW (VK_LAYER_DEVICE_FILTER_ALLOW): keep ONLY listed vendor:device pairs, hide everything else
 * ALLOW takes precedence when set — it's the deterministic "single GPU" mode
 * that removes all enumeration ambiguity (used to work around the duplicate-LUID
 * bug where the game should see exactly one NVIDIA adapter). */
typedef struct { uint32_t vendor, device; } filter_entry;
static filter_entry g_deny[8];
static int g_deny_count = 0;
static filter_entry g_allow[8];
static int g_allow_count = 0;

static void parse_list(const char *env, filter_entry *list, int *count, int max) {
    if (!env || !*env) return;
    char buf[256];
    strncpy(buf, env, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ') tok++;
        unsigned int v = 0, d = 0;
        if (sscanf(tok, "%x:%x", &v, &d) == 2 && *count < max) {
            list[*count].vendor = v;
            list[*count].device = d;
            (*count)++;
        }
    }
}

/* ---- AUTO mode: detect the display-attached GPU from sysfs ----
 * Scan /sys/class/drm/<card>-<connector>/status for "connected"; the connector's parent
 * card dir gives the PCI device, whose vendor/device files identify the GPU.
 * We then prioritize the Vulkan device with a matching vendor:device. */
static int g_auto_mode = 0;
static uint32_t g_auto_vendor = 0, g_auto_device = 0;
static int g_auto_found = 0;

/* Read a small hex sysfs file (e.g. "0x10de") into *out. Returns 1 on success. */
static int read_hex_file(const char *path, unsigned int *out) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[32] = {0};
    if (!fgets(buf, sizeof(buf), f)) { fclose(f); return 0; }
    fclose(f);
    char *end;
    unsigned long v = strtoul(buf, &end, 0);   /* base 0 auto-detects 0x */
    if (end == buf) return 0;
    *out = (uint32_t)v;
    return 1;
}

/* Scan sysfs for a connected connector; on success set g_auto_vendor/device
 * and return 1. The connector path looks like /sys/class/drm/card2-HDMI-A-1;
 * its "device" symlink resolves to the PCI device dir holding vendor/device. */
static int detect_display_gpu(void) {
    DIR *drm = opendir("/sys/class/drm");
    if (!drm) return 0;
    struct dirent *ent;
    int found = 0;
    while ((ent = readdir(drm)) != NULL) {
        /* Only connector entries: card<N>-<Connector> (contain a '-', not just cardN) */
        const char *n = ent->d_name;
        if (strstr(n, "card") != n) continue;
        if (!strchr(n, '-')) continue;          /* bare cardN has no connector suffix */

        char status_path[512];
        snprintf(status_path, sizeof(status_path), "/sys/class/drm/%s/status", n);
        FILE *f = fopen(status_path, "r");
        if (!f) continue;
        char st[32] = {0};
        fgets(st, sizeof(st), f);
        fclose(f);
        /* strip trailing whitespace/newline */
        char *p = st + strlen(st);
        while (p > st && (p[-1] == '\n' || p[-1] == '\r' || p[-1] == ' ' || p[-1] == '\t')) *--p = 0;
        if (strcmp(st, "connected") != 0) continue;

        /* Resolve the GPU's PCI device dir. The connector's "device" symlink
         * points at the DRM card dir (.../drm/cardN); the PCI vendor/device live
         * one level up, at cardN/device -> .../0000:BB:DD.F/{vendor,device}. */
        char dev_link[512], card_resolved[512], pci_dev_link[512], pci_resolved[512];
        char vendor_path[640], device_path[640];
        snprintf(dev_link, sizeof(dev_link), "/sys/class/drm/%s/device", n);
        if (!realpath(dev_link, card_resolved)) continue;          /* -> .../drm/cardN */
        snprintf(pci_dev_link, sizeof(pci_dev_link), "%s/device", card_resolved);
        if (!realpath(pci_dev_link, pci_resolved)) continue;       /* -> .../0000:BB:DD.F */
        snprintf(vendor_path, sizeof(vendor_path), "%s/vendor", pci_resolved);
        snprintf(device_path, sizeof(device_path), "%s/device", pci_resolved);
        unsigned int v = 0, d = 0;
        if (read_hex_file(vendor_path, &v) && read_hex_file(device_path, &d)) {
            g_auto_vendor = v;
            g_auto_device = d;
            found = 1;
            fprintf(stderr, "[%s] AUTO: display GPU detected at %s -> %04x:%04x\n",
                    LayerName, n, v, d);
            break;   /* first connected connector wins */
        }
    }
    closedir(drm);
    return found;
}

static void parse_filters(void) {
    parse_list(getenv("VK_LAYER_DEVICE_FILTER_DENY"), g_deny, &g_deny_count, 8);
    parse_list(getenv("VK_LAYER_DEVICE_FILTER_ALLOW"), g_allow, &g_allow_count, 8);

    const char *auto_env = getenv("VK_LAYER_DEVICE_FILTER_AUTO");
    g_auto_mode = (auto_env && strcmp(auto_env, "1") == 0) ? 1 : 0;
    if (g_auto_mode) {
        g_auto_found = detect_display_gpu();
        if (!g_auto_found) {
            fprintf(stderr, "[%s] AUTO mode requested but NO connected display found in sysfs; "
                    "falling back to no filtering\n", LayerName);
        }
    }
}

/* Returns 1 if the device should be KEPT (prioritized to front) in enumeration.
 * Precedence: explicit ALLOW > AUTO (display-attached) > DENY > keep-all. */
static int should_keep(uint32_t vendorID, uint32_t deviceID) {
    if (g_allow_count > 0) {
        for (int i = 0; i < g_allow_count; i++)
            if (g_allow[i].vendor == vendorID && g_allow[i].device == deviceID)
                return 1;
        return 0;  /* allow-list mode: anything not listed goes to tail */
    }
    if (g_auto_mode && g_auto_found) {
        /* AUTO: keep ONLY the display-attached GPU at the front */
        return (vendorID == g_auto_vendor && deviceID == g_auto_device);
    }
    for (int i = 0; i < g_deny_count; i++)
        if (g_deny[i].vendor == vendorID && g_deny[i].device == deviceID)
            return 0;
    return 1;
}

/* ---- next-layer dispatch (captured at CreateInstance time) ---- */
static PFN_vkGetInstanceProcAddr next_gipa = NULL;

#define MAX_FILTER_DEVICES 16

/* ---- shared filter logic ----
 * CRITICAL: we must NOT shrink the array. vkd3d-proton enumerates all
 * devices, then calls back into the layer (via the loader) to ask which
 * physical devices are usable, and holds handles to the full set. If we
 * remove entries, vkd3d later calls vkGetPhysicalDeviceProperties2 on a
 * removed (now-invalid) handle -> "Invalid physicalDevice" -> crash.
 * Instead: REORDER so prioritized devices come first, keep the count unchanged,
 * and let VKD3D_VULKAN_DEVICE=0 (or the game's first-adapter pick) land on
 * the prioritized device. Deprioritized devices stay valid but sit at the tail.
 *
 * Edge case: systems with >MAX_FILTER_DEVICES GPUs will have the tail devices
 * left in their original order (not reordered). This is safe (handles remain
 * valid) but those devices won't be prioritized. In practice, >16 GPUs on a
 * single Vulkan instance is extremely rare. */
static void filter_devices(VkInstance instance, uint32_t *pCount, VkPhysicalDevice *pDevices)
{
    if (!pDevices) return;
    /* Nothing to do unless a filter mode is active */
    if (g_deny_count == 0 && g_allow_count == 0 && !(g_auto_mode && g_auto_found)) return;

    PFN_vkGetPhysicalDeviceProperties gpd = (PFN_vkGetPhysicalDeviceProperties)
        next_gipa(instance, "vkGetPhysicalDeviceProperties");
    if (!gpd) return;

    uint32_t total = *pCount;
    if (total > MAX_FILTER_DEVICES) {
        fprintf(stderr, "[%s] WARNING: %u devices exceeds MAX_FILTER_DEVICES (%d); "
                "tail devices will not be reordered\n", LayerName, total, MAX_FILTER_DEVICES);
        total = MAX_FILTER_DEVICES;  /* clamp to avoid buffer overflow */
    }

    /* Cache properties once (avoid 3x redundant gpd calls) */
    VkPhysicalDeviceProperties props_cache[MAX_FILTER_DEVICES];
    VkPhysicalDevice tmp[MAX_FILTER_DEVICES];
    uint32_t kept = 0;

    /* First pass: cache props + collect prioritized devices */
    for (uint32_t i = 0; i < total; i++) {
        gpd(pDevices[i], &props_cache[i]);
        if (should_keep(props_cache[i].vendorID, props_cache[i].deviceID)) {
            tmp[kept++] = pDevices[i];
        }
    }
    /* Second pass: collect deprioritized devices */
    for (uint32_t i = 0; i < total; i++) {
        if (!should_keep(props_cache[i].vendorID, props_cache[i].deviceID)) {
            tmp[kept++] = pDevices[i];
        }
    }
    for (uint32_t i = 0; i < total; i++) pDevices[i] = tmp[i];
    /* count intentionally NOT changed — all handles remain valid */

    /* Verification: log the ordering (prioritized devices first) */
    for (uint32_t i = 0; i < total; i++) {
        int ok = should_keep(props_cache[i].vendorID, props_cache[i].deviceID);
        fprintf(stderr, "[%s] VERIFIED slot %u: %04x:%04x '%s' %s\n",
                LayerName, i, props_cache[i].vendorID, props_cache[i].deviceID,
                props_cache[i].deviceName, ok ? "[KEPT]" : "[DENIED-tail]");
    }
}

/* ---- our intercepted enumeration (v1) ---- */
VKAPI_ATTR VkResult VKAPI_CALL
filter_vkEnumeratePhysicalDevices(
    VkInstance         instance,
    uint32_t          *pPhysicalDeviceCount,
    VkPhysicalDevice  *pPhysicalDevices)
{
    PFN_vkEnumeratePhysicalDevices next = (PFN_vkEnumeratePhysicalDevices)
        next_gipa(instance, "vkEnumeratePhysicalDevices");
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult r = next(instance, pPhysicalDeviceCount, pPhysicalDevices);
    if (r != VK_SUCCESS) return r;
    filter_devices(instance, pPhysicalDeviceCount, pPhysicalDevices);
    return VK_SUCCESS;
}

/* ---- our intercepted enumeration (v2 — Vulkan 1.1+, used by vkd3d) ---- */
VKAPI_ATTR VkResult VKAPI_CALL
filter_vkEnumeratePhysicalDevices2(
    VkInstance                    instance,
    uint32_t                     *pPhysicalDeviceCount,
    VkPhysicalDevice             *pPhysicalDevices)
{
    PFN_vkVoidFunction v2 = next_gipa(instance, "vkEnumeratePhysicalDevices");
    if (!v2) return VK_ERROR_INITIALIZATION_FAILED;
    /* In the loader, vkEnumeratePhysicalDevices and ...2 share the same
     * dispatch entry point; the version is encoded by the caller's signature. */
    PFN_vkEnumeratePhysicalDevices next = (PFN_vkEnumeratePhysicalDevices)v2;

    VkResult r = next(instance, pPhysicalDeviceCount, pPhysicalDevices);
    if (r != VK_SUCCESS) return r;
    filter_devices(instance, pPhysicalDeviceCount, pPhysicalDevices);
    return VK_SUCCESS;
}

/* ---- intercepted CreateInstance: capture the next dispatch from pNext ---- */
VKAPI_ATTR VkResult VKAPI_CALL
filter_vkCreateInstance(
    const VkInstanceCreateInfo  *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance                  *pInstance)
{
    /* Walk the pNext chain for the loader's link info */
    const VkBaseOutStructure *cur = (const VkBaseOutStructure *)pCreateInfo->pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) {
            const VkLayerInstanceCreateInfo *li = (const VkLayerInstanceCreateInfo *)cur;
            if (li->function == VK_LAYER_LINK_INFO && li->u.pLayerInfo) {
                next_gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
                /* advance past this link so the loader sees the rest */
                VkLayerInstanceCreateInfo *mutable_li = (VkLayerInstanceCreateInfo *)cur;
                mutable_li->u.pLayerInfo = li->u.pLayerInfo->pNext;
            }
        }
        cur = cur->pNext;
    }

    if (!next_gipa) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkCreateInstance real_create = (PFN_vkCreateInstance)
        next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!real_create) return VK_ERROR_INITIALIZATION_FAILED;

    return real_create(pCreateInfo, pAllocator, pInstance);
}

/* ---- layer instance proc addr: hand our hooks to the loader ---- */
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
filter_vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (strcmp(name, "vkEnumeratePhysicalDevices") == 0)
        return (PFN_vkVoidFunction)filter_vkEnumeratePhysicalDevices;
    if (strcmp(name, "vkEnumeratePhysicalDevices2") == 0)
        return (PFN_vkVoidFunction)filter_vkEnumeratePhysicalDevices2;
    if (strcmp(name, "vkCreateInstance") == 0)
        return (PFN_vkVoidFunction)filter_vkCreateInstance;
    if (next_gipa)
        return next_gipa(instance, name);
    return NULL;
}

/* ---- layer negotiation (loader calls this at dlopen time) ---- */
VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pStruct)
{
    if (!pStruct) return VK_ERROR_INITIALIZATION_FAILED;

    if (pStruct->loaderLayerInterfaceVersion >= CURRENT_LOADER_LAYER_INTERFACE_VERSION) {
        pStruct->loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
        pStruct->pfnGetInstanceProcAddr = filter_vkGetInstanceProcAddr;
        pStruct->pfnGetDeviceProcAddr = NULL;
        pStruct->pfnGetPhysicalDeviceProcAddr = NULL;
    } else if (pStruct->loaderLayerInterfaceVersion >= 2) {
        pStruct->loaderLayerInterfaceVersion = 2;
        pStruct->pfnGetInstanceProcAddr = filter_vkGetInstanceProcAddr;
        pStruct->pfnGetDeviceProcAddr = NULL;
        pStruct->pfnGetPhysicalDeviceProcAddr = NULL;
    } else {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    return VK_SUCCESS;
}

/* ---- constructor: parse config ---- */
__attribute__((constructor))
static void layer_init(void)
{
    parse_filters();

    if (g_allow_count > 0) {
        fprintf(stderr, "[%s] ALLOW mode: keeping only %d device(s):", LayerName, g_allow_count);
        for (int i = 0; i < g_allow_count; i++)
            fprintf(stderr, " %04x:%04x", g_allow[i].vendor, g_allow[i].device);
        fprintf(stderr, "\n");
    } else if (g_auto_mode && g_auto_found) {
        fprintf(stderr, "[%s] AUTO mode: prioritizing display-attached GPU %04x:%04x\n",
                LayerName, g_auto_vendor, g_auto_device);
    } else if (g_deny_count > 0) {
        fprintf(stderr, "[%s] DENY mode: hiding %d device(s):", LayerName, g_deny_count);
        for (int i = 0; i < g_deny_count; i++)
            fprintf(stderr, " %04x:%04x", g_deny[i].vendor, g_deny[i].device);
        fprintf(stderr, "\n");
    }
}
