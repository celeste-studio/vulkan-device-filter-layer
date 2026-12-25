# Vulkan Device Filter Layer

A Vulkan implicit layer that **reorders GPU enumeration** to fix multi-GPU presentation bugs on Linux — most notably [vkd3d-proton #2790](https://github.com/HansKristian-Work/vkd3d-proton/issues/2790), where duplicate adapter LUIDs on identical NVIDIA GPUs cause D3D12 games to crash with `Fatal D3D error (E_INVALIDARG)`.

## The Problem

On systems with two identical-architecture NVIDIA GPUs (e.g., RTX 5090 + RTX PRO 6000, both GB202), the NVIDIA driver reports them with a **duplicate adapter LUID**. When vkd3d-proton (Proton's D3D12→Vulkan translation layer) resolves which GPU to use for presentation, it picks the wrong one — often the headless GPU — and the game crashes:

```
err:vkd3d-proton:dxgi_vk_swap_chain_create_surface: Surface is not supported for presentation.
DXGI: CreateSwapChainForHwnd: Failed to create swap chain, hr -2147024809
Fatal D3D error (2, E_INVALIDARG, 0x80070057)
```

The common workaround is [gamescope](https://github.com/ValveSoftware/gamescope) as a nested Wayland compositor, which owns the presentation surface itself — but adds compositor overhead (in my testing with MH Wilds, removing gamescope recovered ~3-5% FPS, though actual gains vary by game/resolution/driver).

## The Solution

This layer intercepts `vkEnumeratePhysicalDevices` and **reorders** the physical device array so your intended GPU appears first. Games and translation layers that pick the first available device (or respect `VKD3D_VULKAN_DEVICE=0`) will then use the correct GPU — **no gamescope needed**.

**Key design decision: reorder, never remove.** Removing devices from the enumeration array crashes vkd3d-proton (it holds handles to the full device set and calls back into them later). This layer keeps all devices valid and simply sorts prioritized ones to the front.

## Features

- **Three filter modes:**
  - `ALLOW` — prioritize specific GPUs by vendor:device ID (deterministic)
  - `AUTO` — auto-detect the GPU with a monitor attached (follows the cable)
  - `DENY` — deprioritize specific GPUs, keep everything else
- **No per-frame overhead** — only hooks device enumeration (called once at startup, never per-frame)
- **Vendor-agnostic** — works with any GPU vendor (NVIDIA, AMD, Intel)
- **Opt-in per process** — only activates when `VK_DEVICE_FILTER=1` is set; other processes unaffected
- **Linux-only** — uses sysfs for AUTO mode detection

## Installation

### Prerequisites

- Linux with Vulkan loader installed
- A C compiler (`gcc` or `clang`)
- Vulkan headers:
  - **Arch/CachyOS**: `vulkan-headers`
  - **Debian/Ubuntu**: `libvulkan-dev`
  - **Fedora**: `vulkan-headers`
  - **openSUSE**: `vulkan-devel`

### Build and install

```bash
git clone https://github.com/celeste-studio/vulkan-device-filter-layer.git
cd vulkan-device-filter-layer
make
make install
```

`make install` copies the layer and manifest to `~/.local/share/vulkan/implicit_layer.d/` and automatically fixes the `library_path` in the JSON. No root required.

<details>
<summary>Manual install (if you prefer not to use make install)</summary>

```bash
mkdir -p ~/.local/share/vulkan/implicit_layer.d
cp libVkLayer_device_filter.so ~/.local/share/vulkan/implicit_layer.d/
cp src/VkLayer_device_filter.json ~/.local/share/vulkan/implicit_layer.d/
```

Then edit the installed JSON to set `library_path` to the absolute path of the `.so`:

```bash
sed -i "s|library_path.*|\"library_path\": \"$HOME/.local/share/vulkan/implicit_layer.d/libVkLayer_device_filter.so\",|" ~/.local/share/vulkan/implicit_layer.d/VkLayer_device_filter.json
```

</details>

### Verify installation

```bash
VK_DEVICE_FILTER=1 VK_LAYER_DEVICE_FILTER_AUTO=1 vulkaninfo --summary
```

You should see your intended GPU listed first, and log output like:
```
[VK_LAYER_device_filter] AUTO: display GPU detected at card2-HDMI-A-1 -> 10de:2b85
[VK_LAYER_device_filter] AUTO mode: prioritizing display-attached GPU 10de:2b85
[VK_LAYER_device_filter] VERIFIED slot 0: 10de:2b85 'NVIDIA GeForce RTX 5090' [KEPT]
```

## Usage

### Steam launch options

Add the trigger env var to your game's launch options:

**AUTO mode** (follows whichever GPU has the monitor):
```
VK_DEVICE_FILTER=1 VK_LAYER_DEVICE_FILTER_AUTO=1 %command%
```

**ALLOW mode** (explicit GPU selection):
```
VK_DEVICE_FILTER=1 VK_LAYER_DEVICE_FILTER_ALLOW=10de:2b85 %command%
```

**DENY mode** (deprioritize a specific GPU):
```
VK_DEVICE_FILTER=1 VK_LAYER_DEVICE_FILTER_DENY=10de:2bb1 %command%
```

### Real-world example: Monster Hunter Wilds

Before (with gamescope, ~3-5% performance loss):
```
VKD3D_VULKAN_DEVICE=0 gamescope --backend wayland --prefer-vk-device 10de:2b85 -W 3840 -H 2160 -- %command%
```

After (no gamescope, full performance):
```
PROTON_ENABLE_WAYLAND=1 VK_DEVICE_FILTER=1 VK_LAYER_DEVICE_FILTER_AUTO=1 VKD3D_VULKAN_DEVICE=0 %command%
```

**Note:** `PROTON_ENABLE_WAYLAND=1` is required for MH Wilds specifically — the game's XWayland presentation path also fails with duplicate LUIDs. Native Wayland + this layer = no gamescope needed.

### Environment variables

| Variable | Values | Description |
|----------|--------|-------------|
| `VK_DEVICE_FILTER` | `1` | **Trigger** — activates the layer (must be exactly `"1"`) |
| `VK_LAYER_DEVICE_FILTER_ALLOW` | `10de:2b85,10de:2bb1` | Prioritize only these vendor:device pairs |
| `VK_LAYER_DEVICE_FILTER_AUTO` | `1` | Auto-detect display-attached GPU from sysfs |
| `VK_LAYER_DEVICE_FILTER_DENY` | `10de:2bb1` | Deprioritize these vendor:device pairs (move to tail) |
| `DISABLE_LAYER_DEVICE_FILTER` | `1` | **Override** — disables the layer even if trigger is set |

**Precedence:** `ALLOW` > `AUTO` > `DENY`

To find your GPU's vendor:device ID:
```bash
vulkaninfo --summary | grep -E "vendorID|deviceID|deviceName"
```

## Limitations

1. **Linux-only** — uses sysfs (`/sys/class/drm`) for AUTO mode; Windows/macOS won't work
2. **Identical GPUs** — if two GPUs have the *same* vendor:device ID (e.g., two RTX 5090s in SLI), the layer cannot distinguish them. This is a fundamental limitation of vendor:device matching. (The duplicate-LUID bug typically involves GPUs with *different* device IDs, so this layer works for the intended use case.)
3. **First-match assumption** — the layer works because vkd3d-proton and most D3D12 apps pick the *first* device from enumeration order. If a future version changed to last-wins or map-based LUID resolution, reordering alone might not suffice. The layer does NOT modify LUIDs — it only changes enumeration order.
4. **AUTO mode requires sysfs** — `/sys/class/drm` must be mounted (standard on Linux; may not be available in minimal containers or chroots)
5. **Single-GPU systems** — the layer is a no-op (nothing to reorder); safe to install but does nothing

## Uninstalling

```bash
make uninstall
```

Or manually:
```bash
rm ~/.local/share/vulkan/implicit_layer.d/libVkLayer_device_filter.so
rm ~/.local/share/vulkan/implicit_layer.d/VkLayer_device_filter.json
```

## Security Note

This layer modifies GPU enumeration order for processes that set `VK_DEVICE_FILTER=1`. Only enable it for games/applications you trust. If misconfigured, it could cause applications to select the wrong GPU. Use `DISABLE_LAYER_DEVICE_FILTER=1` as an emergency override to disable the layer without uninstalling.

## How It Works

1. **Layer activation**: The Vulkan loader reads the JSON manifest and activates the layer when `VK_DEVICE_FILTER=1` is set (implicit layer, no `VK_INSTANCE_LAYERS` needed).

2. **Device enumeration interception**: The layer hooks `vkEnumeratePhysicalDevices` (and the v2 variant). When an app calls it, the layer:
   - Calls the real enumeration to get all devices
   - Reads each device's vendor:device ID
   - Partitions the array: prioritized devices first, deprioritized devices last
   - Returns the reordered array (count unchanged, all handles valid)

3. **AUTO mode detection**: On layer initialization, scans `/sys/class/drm/*/status` for `connected` connectors, resolves the PCI device, and reads its vendor:device ID. This happens once at startup, not per enumeration.

4. **Performance**: Zero per-frame cost. The layer only hooks enumeration (called 1-5 times at startup). The sysfs scan is one-time. No mallocs or syscalls in hot paths.

## Troubleshooting

**Layer not activating?**
- Check that `VK_DEVICE_FILTER=1` is set (exactly `"1"`, not `"true"` or `"yes"`)
- Verify the JSON is in `~/.local/share/vulkan/implicit_layer.d/` (or `/usr/share/vulkan/implicit_layer.d/`)
- Check `library_path` in the JSON points to the absolute path of the `.so`
- Run with `VK_LOADER_DEBUG=layer` to see loader diagnostics

**Game still crashes?**
- Some games need additional fixes beyond device reordering (e.g., MH Wilds needs `PROTON_ENABLE_WAYLAND=1`)
- Check the game's specific vkd3d-proton issue for other workarounds
- Verify the correct GPU is first: `VK_DEVICE_FILTER=1 VK_LAYER_DEVICE_FILTER_AUTO=1 vulkaninfo --summary`

**AUTO mode not detecting the right GPU?**
- Verify your monitor is connected: `cat /sys/class/drm/card*/status`
- Check which card has `connected`: `grep -r connected /sys/class/drm/card*/status`
- Fall back to ALLOW mode with explicit vendor:device IDs

## Building

```bash
make          # builds libVkLayer_device_filter.so
make clean    # removes build artifacts
```

**Requirements:**
- `gcc` (or `clang`) with C11 support
- Vulkan headers (see [Prerequisites](#prerequisites) for distro-specific package names)
- Linux (uses `dirent.h`, `dlfcn.h`, sysfs)

**Make targets:**
- `make` — build the layer
- `make install` — install to `~/.local/share/vulkan/implicit_layer.d/` (fixes `library_path` automatically)
- `make uninstall` — remove installed files
- `make clean` — remove build artifacts

## License

MIT License — see [LICENSE](LICENSE)

## Credits

- Created as a workaround for [vkd3d-proton #2790](https://github.com/HansKristian-Work/vkd3d-proton/issues/2790) (duplicate LUID bug)
- Tested with Monster Hunter Wilds on CachyOS (Arch-based), NVIDIA RTX 5090 + RTX PRO 6000
- Reviewed (two passes) for correctness and performance

## Related

- [vkd3d-proton #2790](https://github.com/HansKristian-Work/vkd3d-proton/issues/2790) — the duplicate LUID bug
- [gamescope](https://github.com/ValveSoftware/gamescope) — the nested compositor workaround (this layer replaces it)
- [Vulkan Layer Guide](https://registry.khronos.org/vulkan/specs/latest/man/html/VK_LAYER_KHRONOS_validation.html) — official Vulkan layer documentation

---

**Tested on:** CachyOS (Arch-based), NVIDIA driver 620.85.02, Proton-cachyos-slr 11.0, RTX 5090 + RTX PRO 6000 (both GB202), Wayland/KWin session.

**Should work on (untested):** Other Linux distros with Vulkan loader, other NVIDIA/AMD/Intel GPU combinations, Proton or plain Vulkan apps. Please report results.
