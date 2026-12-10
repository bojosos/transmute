#!/usr/bin/env python3
"""Offline generator for src/alchemy/darwin/vulkan/vk_functions.inc.

Parses Khronos Vulkan C headers (vulkan_core.h, vulkan_metal.h, vulkan_macos.h,
vulkan_beta.h) to emit a sorted table of every Vulkan command's name, compact
ARM64->x64 ABI signature, and export flags. Run only when updating the table;
the generated vk_functions.inc is committed so builds never need Python.
"""
from __future__ import annotations

import os
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT_FILE = HERE / "vk_functions.inc"

GLOBAL_COMMANDS = {
    "vkGetInstanceProcAddr",
    "vkEnumerateInstanceVersion",
    "vkEnumerateInstanceExtensionProperties",
    "vkEnumerateInstanceLayerProperties",
    "vkCreateInstance",
}

DIRECT_SUFFIXES = (
    # Core + WSI + Apple surface functions statically imported by MoltenVK/libvulkan clients.
)
WSI_DIRECT = {
    "vkDestroySurfaceKHR",
    "vkGetPhysicalDeviceSurfaceSupportKHR",
    "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
    "vkGetPhysicalDeviceSurfaceFormatsKHR",
    "vkGetPhysicalDeviceSurfacePresentModesKHR",
    "vkCreateSwapchainKHR",
    "vkDestroySwapchainKHR",
    "vkGetSwapchainImagesKHR",
    "vkAcquireNextImageKHR",
    "vkQueuePresentKHR",
    "vkGetDeviceGroupPresentCapabilitiesKHR",
    "vkGetDeviceGroupSurfacePresentModesKHR",
    "vkGetPhysicalDevicePresentRectanglesKHR",
    "vkAcquireNextImage2KHR",
    "vkCreateMetalSurfaceEXT",
    "vkCreateMacOSSurfaceMVK",
}

VENDOR_SUFFIX_RE = re.compile(
    r"(KHR|EXT|NV|NVX|AMD|AMDX|INTEL|ARM|QCOM|VALVE|GOOGLE|FUCHSIA|GGP|NN|MVK|HUAWEI|SEC|QNX|OHOS|LUNARG|MSFT|MESA)$"
)


def find_vulkan_include() -> Path:
    if len(sys.argv) > 1:
        return Path(sys.argv[1])
    if env := os.environ.get("VULKAN_SDK"):
        for sub in ("Include", "include"):
            p = Path(env) / sub / "vulkan"
            if (p / "vulkan_core.h").is_file():
                return p
    sdks = sorted(Path("C:/VulkanSDK").glob("*"), reverse=True)
    for sdk in sdks:
        p = sdk / "Include" / "vulkan"
        if (p / "vulkan_core.h").is_file():
            return p
    p = Path("/usr/include/vulkan")
    if (p / "vulkan_core.h").is_file():
        return p
    raise SystemExit("vulkan_core.h not found; pass path to vulkan/ include directory")


def main() -> None:
    inc = find_vulkan_include()
    header_names = ["vulkan_core.h", "vulkan_metal.h", "vulkan_macos.h", "vulkan_beta.h"]
    texts: list[str] = []
    for name in header_names:
        path = inc / name
        if path.is_file():
            texts.append(path.read_text(encoding="utf-8", errors="ignore"))
    combined = "\n".join(texts)
    # Strip C comments cleanly.
    combined = re.sub(r"/\*.*?\*/", " ", combined, flags=re.S)
    combined = re.sub(r"//[^\n]*", "", combined)

    handles: set[str] = set()
    for m in re.finditer(r"VK_DEFINE_(?:NON_DISPATCHABLE_)?HANDLE\s*\(\s*(\w+)\s*\)", combined):
        handles.add(m.group(1))

    types64: set[str] = {"uint64_t", "int64_t", "size_t", "VkDeviceSize", "VkDeviceAddress", "VkFlags64"}
    types32u: set[str] = {"uint32_t", "VkFlags", "VkBool32", "VkSampleMask"}
    types32s: set[str] = {"int32_t", "int", "VkResult"}
    types16u: set[str] = {"uint16_t"}
    enums: set[str] = set()

    for m in re.finditer(r"\btypedef\s+enum\s+(\w+)", combined):
        enums.add(m.group(1))

    # Fixed-point typedef resolution (handles alias chains like VkAccessFlags2KHR -> VkAccessFlags2 -> VkFlags64).
    typedefs = re.findall(r"\btypedef\s+([\w\s]+?)\s+(\w+)\s*;", combined)
    changed = True
    while changed:
        changed = False
        for base, alias in typedefs:
            base = " ".join(base.split())
            if alias in handles or alias in types64 or alias in types32u or alias in types32s or alias in types16u or alias in enums:
                continue
            if base in handles:
                handles.add(alias); changed = True
            elif base in types64:
                types64.add(alias); changed = True
            elif base in types32u:
                types32u.add(alias); changed = True
            elif base in types32s:
                types32s.add(alias); changed = True
            elif base in types16u:
                types16u.add(alias); changed = True
            elif base in enums:
                enums.add(alias); changed = True

    def classify_ret(ret: str) -> str:
        r = " ".join(ret.split())
        if r == "void":
            return "v"
        if "*" in r or r.startswith("PFN_") or r in handles:
            return "p"
        if r in types32s:
            return "i"
        if r in types32u or r in enums:
            return "I"
        if r in types64:
            return "q"
        raise ValueError(f"Unclassified return type: {r!r}")

    def classify_param(param: str) -> str:
        p = " ".join(param.split())
        if re.search(r"\bVkAllocationCallbacks\s*\*", p):
            return "A"
        if "[" in p:
            return "p"
        if "*" in p:
            return "p"
        # Strip parameter identifier (last token).
        tokens = p.split()
        if len(tokens) < 2:
            raise ValueError(f"Unexpected parameter: {p!r}")
        ty_tokens = [t for t in tokens[:-1] if t not in ("const", "struct", "volatile")]
        ty = " ".join(ty_tokens)
        if ty == "float":
            return "f"
        if ty.startswith("PFN_") or ty in handles:
            return "p"
        if ty in types64:
            return "q"
        if ty in types16u:
            return "S"
        if ty in types32s:
            return "i"
        if ty in types32u or ty in enums:
            return "I"
        raise ValueError(f"Unclassified parameter type {ty!r} in {p!r}")

    pfn_re = re.compile(
        r"typedef\s+([\w\s\*]+?)\s*\(\s*VKAPI_PTR\s*\*\s*PFN_(vk\w+)\s*\)\s*\(([^)]*)\)\s*;",
        re.S,
    )

    entries: dict[str, tuple[str, int]] = {}
    float_funcs: list[tuple[str, str]] = []
    max_args = 0

    for m in pfn_re.finditer(combined):
        ret_raw, name, params_raw = m.group(1), m.group(2), m.group(3)
        # Skip internal callback typedefs if any somehow start with vk.
        ret_code = classify_ret(ret_raw)
        params_clean = " ".join(params_raw.split())
        param_codes: list[str] = []
        if params_clean and params_clean != "void":
            for part in params_clean.split(","):
                param_codes.append(classify_param(part))
        sig = ret_code + "".join(param_codes)
        max_args = max(max_args, len(param_codes))
        if "f" in param_codes:
            float_funcs.append((name, sig))
        flags = 0
        if name in GLOBAL_COMMANDS:
            flags |= 2 | 1
        elif name in WSI_DIRECT or not VENDOR_SUFFIX_RE.search(name):
            flags |= 1
        entries[name] = (sig, flags)

    sorted_names = sorted(entries.keys())
    lines = [
        "// Auto-generated by src/alchemy/darwin/vulkan/vk_functions.py — do not hand-edit.",
        "// Sorted by command name for binary search.",
        "// Signature format: sig[0] = return ('v','i','I','q','p'), sig[1..] = params",
        "//   ('i'=int32, 'I'=uint32/enum/VkFlags, 'S'=uint16, 'q'=uint64, 'p'=ptr/handle,",
        "//    'f'=float, 'A'=const VkAllocationCallbacks* forced to nullptr).",
        "// Flags: 1 = direct core/WSI export, 2 = global command (instance == NULL).",
    ]
    for name in sorted_names:
        sig, flags = entries[name]
        lines.append(f'VK_FN("{name}", "{sig}", {flags})')
    OUT_FILE.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"Wrote {len(sorted_names)} entries to {OUT_FILE}")
    print(f"Max args: {max_args}")
    print(f"Direct exports: {sum(1 for _, (_, fl) in entries.items() if fl & 1)}")
    print(f"Float-arg commands ({len(float_funcs)}): {float_funcs}")


if __name__ == "__main__":
    main()
