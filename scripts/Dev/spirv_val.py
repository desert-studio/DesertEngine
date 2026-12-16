#!/usr/bin/env python3
"""spirv_val.py TREE [--cache DIR] [--env vulkan1.3] [--jobs N] — is every compiled shader in TREE valid SPIR-V?

Runs the Vulkan SDK's spirv-val (--target-env vulkan1.3, no relaxed-layout flags) over every .spv of the engine's
shader cache: the DerivedDataCache bucket ShaderCache (Common/Content/DerivedDataCache.cpp RelativePath,
Engine/Core/ShaderCompiler/ShaderSpirvCache.cpp kSpirvDeriver) under <ProjectDir>/DerivedDataCache, i.e.
  TREE/Projects/*/DerivedDataCache/Buckets/ShaderCache/xx/yy/<hash>.spv   (a project, the sandbox included)
  TREE/DerivedDataCache/Buckets/ShaderCache/...                           (the engine directory as project)
--cache DIR checks DIR instead (machine.json DerivedDataCachePath set to an absolute path, or one bucket).

Prints one line per invalid module: its path, the source file named in its OpString (when the module carries
debug info) and spirv-val's first error line; then the summary
  spirv_files_checked=N valid=V invalid=M
Exit code: 0 all valid, 1 any invalid, 2 no .spv found or no spirv-val.
"""
import argparse
import glob
import os
import shutil
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

BUCKET = os.path.join("DerivedDataCache", "Buckets", "ShaderCache")


def find_spirv_val():
    """spirv-val of $VULKAN_SDK, else the newest C:/VulkanSDK/*, else PATH."""
    candidates = []
    sdk = os.environ.get("VULKAN_SDK")
    if sdk:
        candidates.append(os.path.join(sdk, "Bin", "spirv-val.exe"))
        candidates.append(os.path.join(sdk, "bin", "spirv-val"))
    for root in sorted(glob.glob("C:/VulkanSDK/*"), reverse=True):
        candidates.append(os.path.join(root, "Bin", "spirv-val.exe"))
    for path in candidates:
        if os.path.isfile(path):
            return path
    return shutil.which("spirv-val")


def cache_dirs(tree):
    dirs = glob.glob(os.path.join(tree, "Projects", "*", BUCKET)) + [os.path.join(tree, BUCKET)]
    return [d for d in dirs if os.path.isdir(d)]


def spv_files(dirs):
    files = []
    for d in dirs:
        for root, _, names in os.walk(d):
            files.extend(os.path.join(root, n) for n in names if n.endswith(".spv"))
    return sorted(files)


def source_name(path):
    """The first OpString (opcode 7) of the module: the shader's source file when it was compiled with debug info."""
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError:
        return ""
    if len(data) < 20 or len(data) % 4:
        return ""
    words = struct.unpack("<%dI" % (len(data) // 4), data)
    if words[0] != 0x07230203:
        return ""
    i = 5
    while i < len(words):
        count, opcode = words[i] >> 16, words[i] & 0xFFFF
        if count == 0:
            return ""
        if opcode == 7 and count > 2:
            raw = struct.pack("<%dI" % (count - 2), *words[i + 2:i + count])
            return raw.split(b"\0", 1)[0].decode("utf-8", "replace")
        if opcode == 54:  # OpFunction: the debug section is over
            return ""
        i += count
    return ""


def validate(tool, env, path):
    proc = subprocess.run([tool, "--target-env", env, path], capture_output=True, text=True)
    if proc.returncode == 0:
        return None
    lines = [l.strip() for l in (proc.stderr + proc.stdout).splitlines() if l.strip()]
    return lines[0] if lines else "spirv-val exit %d" % proc.returncode


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("tree", help="engine tree (S:/DesertEngine) or worktree")
    ap.add_argument("--cache", help="check this directory of .spv instead of the tree's ShaderCache buckets")
    ap.add_argument("--env", default="vulkan1.3", help="spirv-val --target-env (default vulkan1.3)")
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4))
    args = ap.parse_args()

    tool = find_spirv_val()
    if not tool:
        print("spirv-val not found: no $VULKAN_SDK, no C:/VulkanSDK/*/Bin/spirv-val.exe, none on PATH")
        return 2
    dirs = [args.cache] if args.cache else cache_dirs(args.tree)
    files = spv_files(dirs)
    if not files:
        print("no .spv under %s (the shader cache fills when the editor or Runtime compiles shaders)"
              % (", ".join(dirs) if dirs else os.path.join(args.tree, "Projects", "*", BUCKET)))
        print("spirv_files_checked=0 valid=0 invalid=0")
        return 2

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        errors = list(pool.map(lambda p: validate(tool, args.env, p), files))

    invalid = [(p, e) for p, e in zip(files, errors) if e is not None]
    for path, err in invalid:
        src = source_name(path)
        print("%s%s: %s" % (path, " (%s)" % src if src else "", err))
    print("spirv_files_checked=%d valid=%d invalid=%d  (%s, %s, %s)"
          % (len(files), len(files) - len(invalid), len(invalid), args.env, os.path.basename(tool), "; ".join(dirs)))
    return 1 if invalid else 0


if __name__ == "__main__":
    sys.exit(main())
