#!/usr/bin/env python3
"""Build a fingerprint-checked FS integration trace KIP from a local FS dump.

This trace payload forwards every native card operation unchanged. It is a hardware
integration test, not a virtual-mount implementation. No SD installation occurs.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from kip_tool import Kip

PREFIX_SIZE = 0x10000
BUILD_REVISION = "r11-reconnect"
NOP = 0xD503201F
FIRMWARE_DIR = ROOT / "fs_hook/firmware"
DEFAULT_PROFILE_PATH = FIRMWARE_DIR / "23.5.0-exfat-runtime.json"
# Hooked game card driver API functions -> payload entry points. Their offsets are per firmware
# (profile "hooks"; port_firmware.py finds them in a new FS).
#   activate/deactivate/mode0/secure/mode4/mode5: card mode changes (central mode function)
#   inserted, valid (activation still valid), read(buf, cap, page, count), status (0x70)
#   id (id set 0xC), header, devid (0x10), imghash (0x20), cert (out_size, buf, size)
#   info11: command 0x11, decrypted card header in a 0x600 buffer
#   errinfo: command 0xE (0x40 bytes); detect: RegisterDetectionEventCallback(callback, arg)
HOOK_SYMBOLS = {
    "activate": "usbcart_trace_activate",
    "deactivate": "usbcart_trace_deactivate",
    "inserted": "usbcart_trace_inserted",
    "valid": "usbcart_trace_valid",
    "read": "usbcart_trace_read",
    "status": "usbcart_trace_status",
    "id": "usbcart_trace_id",
    "header": "usbcart_trace_header",
    "devid": "usbcart_trace_devid",
    "imghash": "usbcart_trace_imghash",
    "cert": "usbcart_trace_cert",
    "info11": "usbcart_trace_info11",
    "mode0": "usbcart_trace_mode0",
    "secure": "usbcart_trace_secure",
    "mode4": "usbcart_trace_mode4",
    "mode5": "usbcart_trace_mode5",
    "errinfo": "usbcart_trace_errinfo",
    "detect": "usbcart_trace_detect",
}
RELOCATABLE_PROLOGUES = {0xA9BF7BFD, 0xA9BE7BFD, 0xA9BD7BFD, 0xD10083FF}


class Profile:
    """Per-firmware facts about FS: hook offsets and the few core instructions we change.

      rtld_skip:        the native RTLD's "is this my own region" b.ne; branched to next_region,
                        because after prefix injection our mapping starts before the module.
      module_end_adrp:  startup's adrp/add x1 pair that points just past the original BSS
                        (the kernel argument block moves behind our appended state).
      nca_header_sign1_branch: tbz right after the NCA header signature-1 RSA check; NOP in the
                        virtual build (converted title-key NCAs have rewritten headers).
    """

    def __init__(self, data, path=None):
        self.data, self.path = data, path
        self.firmware = data["firmware"]
        self.hooks = {name: (int(data["hooks"][name], 16), symbol) for name, symbol in HOOK_SYMBOLS.items()}
        self.rtld_skip = int(data["rtld_skip"]["offset"], 16)
        self.rtld_skip_word = int(data["rtld_skip"]["word"], 16)
        self.rtld_next_region = int(data["rtld_skip"]["next_region"], 16)
        self.module_end_adrp = int(data["module_end_adrp"]["offset"], 16)
        self.module_end_words = tuple(int(w, 16) for w in data["module_end_adrp"]["words"])
        sign1 = data["nca_header_sign1_branch"]
        self.nca_sign1 = (int(sign1["offset"], 16), int(sign1["word"], 16))

    @classmethod
    def load(cls, path):
        path = Path(path)
        return cls(json.loads(path.read_text()), path)


def find_profile(kip):
    """The firmware/*-runtime.json profile made for exactly this FS (text segment hash)."""
    text = hashlib.sha256(kip.data[0]).hexdigest()
    for path in sorted(FIRMWARE_DIR.glob("*-runtime.json")):
        data = json.loads(path.read_text())
        if data.get("segment_sha256", [None])[0] == text:
            return Profile(data, path)
    raise ValueError("No firmware profile matches this FS (text sha256 %s): run fs_hook/port_firmware.py "
                     "to make one" % text)


DEFAULT_PROFILE = Profile.load(DEFAULT_PROFILE_PATH)
# 23.5.0 values, kept for the tests and older scripts.
HOOKS = DEFAULT_PROFILE.hooks
RTLD_SKIP = DEFAULT_PROFILE.rtld_skip
RTLD_NEXT_REGION = DEFAULT_PROFILE.rtld_next_region
MODULE_END_ADRP = DEFAULT_PROFILE.module_end_adrp
NCA_SIGN1_BRANCH = DEFAULT_PROFILE.nca_sign1


def digest(data):
    return hashlib.sha256(data).hexdigest()


def branch(source, destination):
    displacement = destination - source
    if displacement & 3 or not -(1 << 27) <= displacement < (1 << 27):
        raise ValueError("AArch64 branch out of range or unaligned")
    return 0x14000000 | ((displacement >> 2) & 0x3FFFFFF)


def adrp(register, source, destination):
    pages = ((destination & ~0xFFF) - (source & ~0xFFF)) >> 12
    if not 0 <= register <= 30 or not -(1 << 20) <= pages < (1 << 20):
        raise ValueError("ADRP register or displacement out of range")
    value = pages & 0x1FFFFF
    return 0x90000000 | ((value & 3) << 29) | ((value >> 2) << 5) | register


def check_source(kip, manifest):
    profile = manifest if isinstance(manifest, Profile) else Profile(manifest)
    manifest = profile.data
    if kip.tid != int(manifest["program_id"], 16):
        raise ValueError("Not the expected FS program")
    if digest(kip.header[0x80:]) != manifest["capabilities_sha256"]:
        raise ValueError("FS kernel capabilities differ from the source dump")
    for i, expected in enumerate(manifest["segment_sha256"]):
        if digest(kip.data[i]) != expected:
            raise ValueError(f"FS segment {i} differs from the verified source dump")
    for i, expected in enumerate(manifest["segment_ranges"]):
        if kip.segs[i][:2] != expected:
            raise ValueError(f"Unexpected FS segment {i} memory range")
    caps = struct.unpack_from("<32I", kip.header, 0x80)
    allowed = set()
    for cap in caps:
        if cap & 0x1F == 0x0F:
            index = cap >> 29
            mask = (cap >> 5) & 0xFFFFFF
            allowed.update(index * 24 + bit for bit in range(24) if mask & (1 << bit))
    required = {0x08, 0x09, 0x0B, 0x16, 0x1F, 0x21, 0x41, 0x43}
    if not required <= allowed:
        raise ValueError(f"FS lacks required existing SVC permissions: {sorted(required - allowed)}")
    for name, (at, _) in profile.hooks.items():
        word = struct.unpack_from("<I", kip.data[0], at)[0]
        if word != int(manifest["prologues"][name], 16) or word not in RELOCATABLE_PROLOGUES:
            raise ValueError(f"Unverified or non-relocatable hook prologue: {name}")
    for offset, expected in manifest.get("wide_trace", {}).items():
        word = struct.unpack_from("<I", kip.data[0], int(offset, 16))[0]
        # Only "stp x29, x30, [sp, #-N]!" is replayed by the generic counting stubs.
        if word != int(expected, 16) or (word & 0xFFC07FFF) != 0xA9807BFD:
            raise ValueError(f"Unverified wide-trace prologue at {offset}")
    if struct.unpack_from("<I", kip.data[0], profile.rtld_skip)[0] != profile.rtld_skip_word:
        raise ValueError("Unrecognized native RTLD region-scan branch")
    if branch_target(profile.rtld_skip, profile.rtld_skip_word) != profile.rtld_next_region:
        raise ValueError("RTLD region-scan branch does not lead to the next-region loop")
    if struct.unpack_from("<II", kip.data[0], profile.module_end_adrp) != profile.module_end_words:
        raise ValueError("Unrecognized native module-end argument sequence")
    return profile


def branch_target(at, word):
    """Target of a b.cond (only form the RTLD check uses)."""
    if (word & 0xFF000010) != 0x54000000:
        raise ValueError("not a conditional branch")
    imm = (word >> 5) & 0x7FFFF
    if imm & 0x40000:
        imm -= 1 << 19
    return at + imm * 4


def elf_symbols(path):
    raw = path.read_bytes()
    if raw[:6] != b"\x7fELF\x02\x01":
        raise ValueError("Expected a little-endian ELF64 payload")
    section_offset = struct.unpack_from("<Q", raw, 0x28)[0]
    section_size, section_count = struct.unpack_from("<HH", raw, 0x3A)
    sections = [struct.unpack_from("<IIQQQQIIQQ", raw, section_offset + i * section_size)
                for i in range(section_count)]
    result = {}
    shstr = sections[struct.unpack_from("<H", raw, 0x3E)[0]]
    shnames = raw[shstr[4]:shstr[4] + shstr[5]]
    for section in sections:
        if section[1] in (4, 9) and section[5]:
            raise ValueError("Payload contains unapplied ELF relocations")
        section_name = shnames[section[0]:shnames.index(b"\0", section[0])].decode()
        if section_name.startswith(".got") and section[5]:
            raise ValueError("Payload uses a GOT; nothing inside FS would relocate it")
        if section[1] != 2:
            continue
        strings = sections[section[6]]
        names = raw[strings[4]:strings[4] + strings[5]]
        for at in range(section[4], section[4] + section[5], section[9]):
            name, info, other, index, value, size = struct.unpack_from("<IBBHQQ", raw, at)
            if not name:
                continue
            text = names[name:names.index(b"\0", name)].decode()
            if index == 0:
                raise ValueError(f"Undefined payload symbol: {text}")
            result[text] = value
    return result


def check_zero_state_object(path):
    raw = path.read_bytes()
    offset = struct.unpack_from("<Q", raw, 0x28)[0]
    size, count, string_index = struct.unpack_from("<HHH", raw, 0x3A)
    sections = [struct.unpack_from("<IIQQQQIIQQ", raw, offset+i*size) for i in range(count)]
    strings = sections[string_index]
    names = raw[strings[4]:strings[4]+strings[5]]
    data_indices = set()
    for i, section in enumerate(sections):
        name = names[section[0]:names.index(b"\0", section[0])].decode()
        if name.startswith(".data"):
            data_indices.add(i)
            if section[1] == 1 and any(raw[section[4]:section[4]+section[5]]):
                raise ValueError("Payload contains nonzero writable initializers; only BSS is supported")
    for section in sections:
        if section[1] in (4,9) and section[7] in data_indices and section[5]:
            raise ValueError("Payload contains writable pointer initializers requiring relocation")


def assemble_kip(kip, code, state, symbols, trace, wide=(), skip_nca_sign1=False, profile=DEFAULT_PROFILE):
    if len(code) > PREFIX_SIZE or symbols["_start"] != 0:
        raise ValueError("Payload exceeds its aligned prefix reservation")
    expected_data = kip.segs[3][0] + kip.segs[3][1] + PREFIX_SIZE
    if symbols["__payload_data_start"] != expected_data:
        raise ValueError("Payload state overlaps original FS memory")
    text = bytearray(code.ljust(PREFIX_SIZE, b"\0") + kip.data[0])
    patches = []
    core_patches = []
    # The native RTLD scans executable mappings. After prefix injection the mapping
    # begins before Nintendo's module base, so its self-region comparison no longer
    # skips it. Do not parse our non-MOD0 prefix as another Nintendo module.
    runtime_changes = (
        ("rtld_skip_prefixed_self_region", profile.rtld_skip,
         branch(PREFIX_SIZE+profile.rtld_skip, PREFIX_SIZE+profile.rtld_next_region)),
        # Native startup passes an argument-block pointer immediately after the
        # original code/BSS allocation. Our appended BSS moves that kernel block.
        ("native_module_end_argument", profile.module_end_adrp,
         adrp(1, PREFIX_SIZE+profile.module_end_adrp, expected_data+len(state))),
    )
    if skip_nca_sign1:
        at, expected = profile.nca_sign1
        if struct.unpack_from("<I", kip.data[0], at)[0] != expected:
            raise ValueError("NCA header signature check not found where expected (fs+0x%x)" % at)
        runtime_changes += (("skip_nca_header_sign1", at, NOP),)
    for name, offset, word in runtime_changes:
        if word != struct.unpack_from("<I", kip.data[0], offset)[0]:
            struct.pack_into("<I", text, PREFIX_SIZE+offset, word)
            core_patches.append({"name": name, "original_offset": hex(offset), "instruction": hex(word)})
    if trace:
        for name, (offset, destination) in profile.hooks.items():
            at = PREFIX_SIZE + offset
            word = branch(at, symbols[destination])
            struct.pack_into("<I", text, at, word)
            patches.append({"name": name, "original_offset": hex(offset),
                            "destination": hex(symbols[destination]), "instruction": hex(word)})
        for index, offset in enumerate(wide):
            at = PREFIX_SIZE + offset
            word = branch(at, symbols[f"usbcart_wide_{index}"])
            struct.pack_into("<I", text, at, word)
            patches.append({"name": f"wide_{index}", "original_offset": hex(offset),
                            "destination": hex(symbols[f"usbcart_wide_{index}"]), "instruction": hex(word)})
    if any(state):
        raise ValueError("Payload writable state must be entirely zero-initialized BSS")
    data_start = kip.segs[2][0] + PREFIX_SIZE
    header = bytearray(kip.header)
    header[0x1F] &= ~7
    ranges = [
        (0, len(text), len(text), kip.segs[0][3]),
        (kip.segs[1][0] + PREFIX_SIZE, len(kip.data[1]), len(kip.data[1]), kip.segs[1][3]),
        (data_start, len(kip.data[2]), len(kip.data[2]), kip.segs[2][3]),
        (kip.segs[3][0] + PREFIX_SIZE, kip.segs[3][1] + len(state), 0, kip.segs[3][3]),
    ]
    for i, value in enumerate(ranges):
        struct.pack_into("<4I", header, 0x20 + i * 16, *value)
    result = bytes(header) + bytes(text) + kip.data[1] + kip.data[2]
    check = Kip(result)
    original = bytearray(check.data[0][PREFIX_SIZE:])
    for _, (at, _) in profile.hooks.items():
        original[at:at + 4] = kip.data[0][at:at + 4]
    for at in wide:
        original[at:at + 4] = kip.data[0][at:at + 4]
    for _, at, _ in runtime_changes:
        original[at:at + 4] = kip.data[0][at:at + 4]
    if bytes(original) != kip.data[0] or check.data[1] != kip.data[1] or check.data[2][:len(kip.data[2])] != kip.data[2]:
        raise ValueError("Original FS bytes changed outside the approved hook words")
    if check.header[0x80:] != kip.header[0x80:]:
        raise ValueError("Original kernel capabilities changed")
    return result, patches, core_patches


def toolchain(kind, devkitpro, libnx_include):
    """devkitA64 (default) or LLVM (clang + ld.lld; libnx/newlib headers only)."""
    extension = ".exe" if os.name == "nt" else ""
    if kind == "llvm":
        return {"cc": ["clang", "--target=aarch64-none-elf"], "objcopy": "llvm-objcopy",
                # libnx designated-initializer macros: gcc accepts them silently, clang warns.
                "extra": ["-Wno-missing-field-initializers", "-Wno-c23-extensions"],
                "include": [str(ROOT / "fs_hook/payload/llvm-include"), str(libnx_include), os.environ.get("NEWLIB_INCLUDE", "/usr/include/newlib")],
                "link": lambda script, objects, elf: ["ld.lld.exe" if os.name == "nt" else "ld.lld", "--gc-sections", "--build-id=none", "-Bsymbolic",
                                                      "-T", str(script), *objects, "-o", str(elf)]}
    gcc = str(devkitpro / f"devkitA64/bin/aarch64-none-elf-gcc{extension}")
    return {"cc": [gcc], "objcopy": str(devkitpro / f"devkitA64/bin/aarch64-none-elf-objcopy{extension}"),
            "include": [str(libnx_include)],
            "link": lambda script, objects, elf: [gcc, "-nostdlib", "-Wl,--gc-sections", "-Wl,--build-id=none",
                                                  "-Wl,-Bsymbolic", "-T", str(script), *objects, "-lgcc", "-o", str(elf)]}


def build(fs_path, output, devkitpro, mode, kind="devkitpro", libnx_include=None, profile_path=None,
          source_bytes=None, write_kip=True):
    fs_path, output, devkitpro = fs_path.resolve(), output.resolve(), devkitpro.resolve()
    tools = toolchain(kind, devkitpro, Path(libnx_include) if libnx_include else devkitpro / "libnx/include")
    kip = Kip(source_bytes if source_bytes is not None else fs_path.read_bytes())
    profile = Profile.load(profile_path) if profile_path else find_profile(kip)
    check_source(kip, profile)
    manifest = profile.data
    output.mkdir(parents=True, exist_ok=True)
    tool_env = dict(os.environ, TMPDIR=str(output), TMP=str(output), TEMP=str(output))
    state_at = kip.segs[3][0] + kip.segs[3][1] + PREFIX_SIZE
    linker = output / "payload.ld"
    retain_hooks = "KEEP(*(.text.usbcart_trace_*)) KEEP(*(.usbcart.trampolines))" if mode != "entry" else ""
    linker.write_text(f"""OUTPUT_ARCH(aarch64)
ENTRY(_start)
PHDRS {{ code PT_LOAD FLAGS(5); data PT_LOAD FLAGS(6); }}
SECTIONS {{
 . = 0;
 .payload.text : {{ KEEP(*(.usbcart.start)) {retain_hooks} *(.text*) *(.rodata*) }} :code
 __payload_code_end = .;
 __original_text = 0x{PREFIX_SIZE:x};
 ASSERT(__payload_code_end <= __original_text, "Payload prefix too small")
 . = 0x{state_at:x};
 __payload_data_start = .;
 .payload.data (NOLOAD) : {{ *(.data*) *(.bss*) *(COMMON) . = ALIGN(0x1000); }} :data
 __payload_data_end = .;
 /DISCARD/ : {{ *(.comment*) *(.note*) *(.eh_frame*) }}
}}
""")
    trampolines = output / "trampolines.S"
    assembly = [".section .usbcart.trampolines,\"ax\",%progbits"]
    for name, (at, _) in profile.hooks.items():
        word = struct.unpack_from("<I", kip.data[0], at)[0]
        assembly.extend([f".global usbcart_original_{name}", f"usbcart_original_{name}:",
                         f".inst 0x{word:08x}", f"b __original_text + 0x{at + 4:x}"])
    hooked = mode in ("trace", "virtual")
    wide = [int(o, 16) for o in manifest.get("wide_trace", {})] if hooked else []
    for index, at in enumerate(wide):
        word = struct.unpack_from("<I", kip.data[0], at)[0]
        # Call-through stub: run the original with the caller's x0-x8 untouched, then log
        # (index, result, first argument, caller) in order. None of these functions takes
        # stack arguments (checked when the list was made), so the 0x20 frame is safe.
        assembly.extend([
            f".global usbcart_original_wide_{index}", f"usbcart_original_wide_{index}:",
            f".inst 0x{word:08x}", f"b __original_text + 0x{at + 4:x}",
            f".global usbcart_wide_{index}", f"usbcart_wide_{index}:",
            "stp x29, x30, [sp, #-0x20]!", "mov x29, sp", "str x0, [sp, #0x10]",
            f"bl usbcart_original_wide_{index}",
            "str x0, [sp, #0x18]", "mov x1, x0", "ldr x2, [sp, #0x10]", "ldr x3, [sp, #0x08]",
            f"mov w0, #{index}", "bl usbcart_wide_leave",
            "ldr x0, [sp, #0x18]", "ldp x29, x30, [sp], #0x20", "ret"])
    assembly.extend([".section .rodata.usbcart_wide,\"a\",%progbits", ".balign 4",
                     ".global usbcart_wide_count", ".hidden usbcart_wide_count", f"usbcart_wide_count: .word {len(wide)}",
                     ".global usbcart_wide_offsets", ".hidden usbcart_wide_offsets", "usbcart_wide_offsets:"] +
                    [f".word 0x{at:x}" for at in wide] + [".word 0"])
    trampolines.write_text("\n".join(assembly) + "\n")
    entry_source = ROOT / "fs_hook/payload/start.S"
    if mode == "entry":
        entry_source = output / "entry-only.S"
        entry_source.write_text('.section .usbcart.start,"ax",%progbits\n.global _start\n_start:\n b __original_text\n')
    flags = ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-march=armv8-a",
             "-mgeneral-regs-only", "-fpie", "-mno-outline-atomics", "-ffreestanding",
             "-fno-builtin", "-fno-stack-protector", "-ffunction-sections", "-fdata-sections",
             "-DUSBCART_WORKER_PRIORITY=" + str(kip.header[0x1C]),
             *(["-DUSBCART_VIRTUAL=1"] if mode == "virtual" else []),
             *["-I" + path for path in tools["include"]]]
    objects = []
    sources = [ROOT / "fs_hook/payload/runtime.c", ROOT / "fs_hook/payload/svc.S", entry_source, trampolines]
    if mode == "virtual":
        sources += [ROOT / "fs_hook/source/usbcart_fs_backend.c", ROOT / "fs_hook/source/usbcart_fs_ipc.c"]
    for source in sources:
        obj = output / (source.stem + ".o")
        subprocess.run([*tools["cc"], *flags, *tools.get("extra", []), "-c", str(source), "-o", str(obj)], check=True, env=tool_env)
        check_zero_state_object(obj)
        objects.append(str(obj))
    elf = output / "payload.elf"
    subprocess.run(tools["link"](linker, objects, elf), check=True, env=tool_env)
    symbols = elf_symbols(elf)
    code, state = output / "payload-code.bin", output / "payload-state.bin"
    subprocess.run([tools["objcopy"], "-O", "binary", "--only-section=.payload.text",
                    str(elf), str(code)], check=True, env=tool_env)
    state_size = symbols["__payload_data_end"] - symbols["__payload_data_start"]
    state.write_bytes(bytes(state_size))
    result, patches, core_patches = assemble_kip(kip, code.read_bytes(), state.read_bytes(), symbols, hooked, wide, mode == "virtual", profile)
    destination = output / ("fs-usbcart-" + mode + ".kip")
    if write_kip:
        destination.write_bytes(result)
    report = {"mode": mode, "virtual_mount": mode == "virtual", "hardware_tested": False,
              "firmware": manifest["firmware"], "source_text_sha256": digest(kip.data[0]),
              "output_sha256": digest(result), "prefix_size": PREFIX_SIZE,
              "state_address": hex(state_at), "state_size": state_size,
              "state_storage": "zero-filled BSS", "patches": patches,
              "core_patches": core_patches, "build_revision": BUILD_REVISION,
              "worker_enabled": mode != "entry",
              "profile": profile.path.name if profile.path else None,
              "ported_from": manifest.get("ported_from"),
              "native_entry_branch": symbols.get("usbcart_native_entry_branch")}
    (output / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    what = ("reads come from cm:ucart while a USB Cart Mounter card is inserted" if mode == "virtual"
            else "native reads pass through; no virtual mounting")
    if write_kip:
        print(f"Built {destination}\nMode: {mode}; {what}; not hardware tested.")
        return destination
    return result, report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fs", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--mode", choices=("entry", "bootstrap", "trace", "virtual"), default="entry")
    parser.add_argument("--devkitpro", type=Path, default=Path(os.environ.get("DEVKITPRO", "C:/devkitPro" if os.name == "nt" else "/opt/devkitpro")))
    parser.add_argument("--toolchain", choices=("devkitpro", "llvm"), default="devkitpro",
                        help="llvm: clang + ld.lld, needs --libnx-include and newlib headers")
    parser.add_argument("--libnx-include", type=Path, help="libnx include directory (default: <devkitpro>/libnx/include)")
    parser.add_argument("--profile", type=Path,
                        help="firmware profile (default: the fs_hook/firmware/*-runtime.json made for this FS)")
    args = parser.parse_args()
    try:
        build(args.fs, args.out, args.devkitpro, args.mode, args.toolchain, args.libnx_include, args.profile)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"FS payload build failed: {exc}\n")


if __name__ == "__main__":
    main()
