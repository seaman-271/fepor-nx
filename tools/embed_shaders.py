#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile the Switch renderer shaders with uam and write a C++ header with the
DKSH bytes (embedded in the NRO; uam is a build-time PC tool only).

usage: tools/embed_shaders.py UAM SHADER_DIR OUT_HEADER
"""
import concurrent.futures
import os
import subprocess
import sys

SHADERS = [
    ("map.vert", "vert", "kDksh_map_vert"),
    ("fepor.vert", "vert", "kDksh_fepor_vert"),
    ("fepor1.vert", "vert", "kDksh_fepor1_vert"),
    ("quad.vert", "vert", "kDksh_quad_vert"),
    ("fepor.frag", "frag", "kDksh_fepor_frag"),
    ("fepor1.frag", "frag", "kDksh_fepor1_frag"),
    ("fepor_fast.frag", "frag", "kDksh_fepor_fast_frag"),
    ("fepor_shadow.frag", "frag", "kDksh_fepor_shadow_frag"),
    ("fepor_tev5.frag", "frag", "kDksh_fepor_tev5_frag"),
    ("fepor_tev4.frag", "frag", "kDksh_fepor_tev4_frag"),
    ("fepor_tev3.frag", "frag", "kDksh_fepor_tev3_frag"),
    ("fepor_tev2.frag", "frag", "kDksh_fepor_tev2_frag"),
    ("efb_copy.frag", "frag", "kDksh_efb_copy_frag"),
    ("present.frag", "frag", "kDksh_present_frag"),
    ("overlay.frag", "frag", "kDksh_overlay_frag"),
    ("smaa_edges.frag", "frag", "kDksh_smaa_edges_frag"),
    ("smaa_weights.frag", "frag", "kDksh_smaa_weights_frag"),
    ("smaa_blend.frag", "frag", "kDksh_smaa_blend_frag"),
    ("crt.frag", "frag", "kDksh_crt_frag"),
]


# Every TEV fragment shader also gets a fogged variant (<symbol>_fog), made
# from the same source: the output colour is blended with the fog at the end of
# main(). The plain variants stay exactly as written, so draws without fog cost
# nothing extra. The fog terms come with the texture coordinates (write_fog
# in the .vert files) and the parameters from a small uniform block, FogUbo in
# renderer.h. No depth and no varyings of its own: gl_FragCoord.z and extra
# varyings both looked wrong, on the console only.
FOG_BLOCK = """
layout(location = 2, component = 3) in float v_fogW;
layout(location = 3, component = 3) in float v_fogD;
layout(location = 4, component = 3) in float v_fogX;
layout(std140, binding = 1) uniform FogBlock
{
    vec4 fogA, fogColor;  // FogUbo in renderer.h
} F;

vec3 apply_fog(vec3 colour)
{
    const float iw = 1.0 / v_fogW;
    float ze, r;
    if (F.fogA.w != 0.0) {
        ze = F.fogA.x * v_fogX * iw;  // orthographic: A * z, no range term
        r = 0.0;
    } else {
        ze = F.fogA.x * v_fogW / max(v_fogD, 1e-9);
        r = v_fogX * iw;
        r *= r;  // sqrt(1 + r) for r <= 0.25, to 0.1 %
    }
    float f = clamp(ze * (1.0 + r * (0.5 - 0.125 * r)) - F.fogA.z, 0.0, 1.0);
"""
# GX curves 4 to 7. The game only sets the linear one; the renderer sends any
# other to the generic shaders.
FOG_CURVES = """    const int curve = int(F.fogColor.w);
    if (curve > 3) {
        if (curve > 5) f = 1.0 - f;
        if ((curve & 1) != 0) f *= f;
        f = exp2(-8.0 * f);
        if (curve < 6) f = 1.0 - f;
    }
"""
FOG_END = """    return mix(colour, F.fogColor.rgb, f);
}
"""


# Passes over whole pictures: no fogged variant.
PICTURE_SHADERS = ("efb_copy.frag", "present.frag", "overlay.frag", "smaa_edges.frag", "smaa_weights.frag",
                   "smaa_blend.frag", "crt.frag")


def fog_source(src, curves=False):
    assert src.count("void main()") == 1 and src.rstrip().endswith("}")
    src = src.replace("void main()", FOG_BLOCK + (FOG_CURVES if curves else "") + FOG_END + "\nvoid main()", 1).rstrip()
    return src[:-1] + "    outColor.rgb = apply_fog(outColor.rgb);\n}\n"


# Vertex shaders with a fogged variant. Not fepor1.vert: on the console its
# fogged build gave the texture coordinates as the fog colour (blue models), so
# fogged one-stage draws use fepor.vert.
FOG_VERTS = ("fepor.vert", "map.vert", "rigid5.vert")


def compile_fog(uam, src_dir, out_dir, name):
    text = open(os.path.join(src_dir, name)).read()
    if name.endswith(".vert"):
        assert text.count("#version 460\n") == 1 and "#ifdef FOG" in text
        text = text.replace("#version 460\n", "#version 460\n#define FOG 1\n", 1)
    else:
        text = fog_source(text, name.startswith("fepor"))
    src = os.path.join(out_dir, "fog_" + name)
    with open(src, "w") as f:
        f.write(text)
    return src


def key_hash(words):
    h = 0xcbf29ce484222325
    for w in words:
        h = ((h ^ w) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


def spec_source(template, words):
    """fepor.frag with one TEV configuration (render/tev_spec.h key) as constants."""
    w0, sw = words[0], words[1]
    stages = w0 & 31
    assert len(words) == 2 + 3 * stages and 1 <= stages <= 16, words
    swaps = [[(sw >> ((t * 4 + c) * 2)) & 3 for c in range(4)] for t in range(4)]
    pre = ["#define SPEC 1",
           "#define SPEC_AC0 %d" % ((w0 >> 8) & 7),
           "#define SPEC_AC1 %d" % ((w0 >> 11) & 7),
           "#define SPEC_LOGIC %d" % ((w0 >> 14) & 3),
           "const ivec4 kSwaps[4] = ivec4[4](%s);" % ", ".join("ivec4(%d, %d, %d, %d)" % tuple(t) for t in swaps),
           "#define SPEC_STAGES " + " ".join("tev_stage(%d, %d, %d, %d);" % (n, words[2 + 3 * n], words[3 + 3 * n],
                                                                            words[4 + 3 * n]) for n in range(stages))]
    head, rest = template.split("\n", 1)
    assert head.startswith("#version")
    return head + "\n// specialisation " + ".".join("%x" % w for w in words) + "\n" + "\n".join(pre) + "\n" + rest


def canonical_env(env, zero, at, width):
    """The same as canonical_env() in render/tev_spec.h: one form for settings that compute the same value."""
    if (env >> 16) & 3 == 3 or (env >> (at + 3 * width)) & zero != zero:
        return env
    c, b = (env >> (at + width)) & zero, (env >> (at + 2 * width)) & zero
    if b == zero or c == zero:
        b = c = zero
        env &= ~(1 << 18)
    else:
        b, c = max(b, c), min(b, c)
    mask = zero << (at + width) | zero << (at + 2 * width)
    return env & ~mask | c << (at + width) | b << (at + 2 * width)


def canonical_key(words):
    words = list(words)
    for i in range(2, len(words), 3):
        words[i] = canonical_env(words[i], 15, 0, 4)
        words[i + 1] = canonical_env(words[i + 1], 7, 4, 3)
    return words


# Later chapters stack the same few layers in combinations of their own. Rather
# than wait for each to turn up, build them all: a base, the shade of an EFB copy
# or not, and up to two more textures or a tint over it.
# Each base: its stages (colour, alpha, texture word), the textures it uses and
# whether it can be shaded.
WATER = [0x8F8AF, 0x8FFE0, 0x1, 0x38F8A0, 0x8FF80, 0x13]
FAMILY_BASES = (
    ([0x8F8AF, 0x8F2F0, 0x1], 1, True),  # texture times vertex colour
    ([0x8FFFA, 0x8FFD0, 0x0], 0, True),  # vertex colour alone
    ([0x48F8AF, 0x48FFF0, 0x1, 0x88F8AF, 0x88FFF0, 0x13, 0x8248F, 0x8FFE0, 0x25], 3, True),  # two textures and a mask
    (WATER, 2, False),
    (WATER + [0x8F8D0, 0xCF300, 0x25], 3, False),
)
FAMILY_TINTS = ([0x8F06F, 0x8FF80, 0x180], [0x8FC40, 0x8FF80, 0x180])  # units: grey, highlight
FAMILY_TESTS = (0x3C00, 0x3E00, 0x3F00)  # alpha test: greater, greater or equal, none
MULTIPLY, HAZE = 0x8F08F, 0x8DF80  # how a texture is laid over the rest; haze is the desert's
OPAQUE, KEEP_ALPHA = 0x8FF80, 0xCFF80
FAMILY_LAYERS = ((MULTIPLY, OPAQUE), (MULTIPLY, KEEP_ALPHA), (HAZE, OPAQUE))


def family_keys():
    def textured(slot, colour, alpha, flags=0):
        return [colour, alpha, 1 | slot << 1 | slot << 4 | flags]

    keys = []
    for base, used, shadeable in FAMILY_BASES:
        for shade in (0, 1) if shadeable else (0,):
            below = base + (textured(used, 0xCFFF0, 0xCFA00, 1 << 9) if shade else [])
            slot = used + shade
            # Over a plain colour the layers also come without a vertex colour channel (3).
            for channel in (0, 3 << 7) if used == 0 else (0,):
                first = [textured(slot, *layer, channel) for layer in FAMILY_LAYERS]
                second = [textured(slot + 1, *layer, channel) for layer in FAMILY_LAYERS]
                for top in [[], *FAMILY_TINTS, *first, *(first[0] + layer for layer in second)]:
                    stages = below + top
                    count = len(stages) // 3
                    keys += [canonical_key([test | (count == 1) << 5 | count, 0xE4] + stages) for test in FAMILY_TESTS]
    return keys


def scanned_keys(path):
    if not os.path.isfile(path):
        return []
    return [canonical_key([int(x, 16) for x in line.strip().split(".")])
            for line in open(path) if line.strip() and not line.startswith("#")]


def compile_specs(uam, src_dir, out_dir):
    keys_path = os.path.join(src_dir, "spec_keys.txt")
    if not os.path.isfile(keys_path):
        return []
    keys = []
    for line in open(keys_path):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        words = canonical_key([int(x, 16) for x in line.split()[0].split(".")])
        if words not in keys:
            keys.append(words)
    seen = {tuple(words) for words in keys}
    others = [[test | words[0] & 0xFF] + words[1:] for words in keys for test in FAMILY_TESTS]
    for words in others + family_keys() + scanned_keys(os.path.join(src_dir, "model_keys.txt")):
        if tuple(words) not in seen:
            seen.add(tuple(words))
            keys.append(words)
    template = open(os.path.join(src_dir, "fepor.frag")).read()
    plain = len(keys)
    spec_dir = os.path.join(out_dir, "spec")
    os.makedirs(spec_dir, exist_ok=True)

    def one(i):
        src = os.path.join(spec_dir, "spec_%d.frag" % i)
        dksh = os.path.join(spec_dir, "spec_%d.dksh" % i)
        with open(src, "w") as f:
            text = spec_source(template, keys[i % plain])
            f.write(fog_source(text) if i >= plain else text)
        if os.path.exists(dksh):
            os.remove(dksh)
        res = subprocess.run([uam, "-s", "frag", "-o", dksh, src], capture_output=True, text=True)
        if res.returncode != 0 or res.stdout.strip() or res.stderr.strip() or not os.path.exists(dksh):
            sys.stderr.write("embed_shaders: uam failed for %s\n%s%s" % (src, res.stdout, res.stderr))
            sys.exit(1)
        return open(dksh, "rb").read()

    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        blobs = list(ex.map(one, range(2 * plain)))
    return list(zip(keys, blobs[:plain], blobs[plain:]))


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    uam, src_dir, out_header = sys.argv[1:4]
    out_dir = os.path.dirname(os.path.abspath(out_header))
    os.makedirs(out_dir, exist_ok=True)
    lines = [
        "// SPDX-License-Identifier: GPL-2.0-or-later",
        "// Generated by tools/embed_shaders.py (uam %s). Do not edit." % os.path.basename(uam),
        "#pragma once",
        "",
        "namespace fepor_nx {",
        "",
    ]
    total = 0
    extra = [("direct_%d.frag" % i, "frag", "kDksh_direct_%d" % i)
             for i in range(2,6) if os.path.isfile(os.path.join(src_dir,"direct_%d.frag" % i))]
    if os.path.isfile(os.path.join(src_dir, "direct_3b.frag")):
        extra.append(("direct_3b.frag", "frag", "kDksh_direct_3b"))
    if os.path.isfile(os.path.join(src_dir, "rigid5.vert")):
        extra.append(("rigid5.vert","vert","kDksh_rigid5"))
        extra.extend(("affine%d.frag"%i,"frag","kDksh_affine%d"%i) for i in range(2,6))
    jobs = [(name, stage, symbol, os.path.join(src_dir, name)) for name, stage, symbol in SHADERS + extra]
    jobs += [("fog_" + name, stage, symbol + "_fog", compile_fog(uam, src_dir, out_dir, name))
             for name, stage, symbol in SHADERS + extra
             if name in FOG_VERTS or (stage == "frag" and name not in PICTURE_SHADERS)]
    for name, stage, symbol, src in jobs:
        dksh = os.path.join(out_dir, name + ".dksh")
        if os.path.exists(dksh):
            os.remove(dksh)
        res = subprocess.run([uam, "-s", stage, "-o", dksh, src], capture_output=True, text=True)
        if res.returncode != 0 or res.stdout.strip() or res.stderr.strip() or not os.path.exists(dksh):
            sys.stderr.write("embed_shaders: uam failed for %s (%s)\n%s%s" % (name, stage, res.stdout, res.stderr))
            sys.exit(1)
        data = open(dksh, "rb").read()
        total += len(data)
        lines.append("alignas(16) inline constexpr unsigned char %s[] = {" % symbol)
        for i in range(0, len(data), 16):
            lines.append("    " + ", ".join("0x%02x" % b for b in data[i:i + 16]) + ",")
        lines.append("};")
        lines.append("inline constexpr unsigned int %s_size = %d;" % (symbol, len(data)))
        lines.append("")
        sys.stderr.write("embed_shaders: %-13s %s %6d bytes\n" % (name, stage, len(data)))
    specs = compile_specs(uam, src_dir, out_dir)
    spec_total = 0
    for i, (words, plain, fogged) in enumerate(specs):
        for suffix, data in (("", plain), ("_fog", fogged)):
            spec_total += len(data)
            lines.append("alignas(16) inline constexpr unsigned char kDksh_spec_%d%s[] = {" % (i, suffix))
            for j in range(0, len(data), 16):
                lines.append("    " + ",".join("0x%02x" % b for b in data[j:j + 16]) + ",")
            lines.append("};")
    lines.append("// Specialised TEV shaders, one per key of shaders/spec_keys.txt")
    lines.append("struct SpecShader { unsigned long long hash; unsigned int n; unsigned int words[50];"
                 " const unsigned char* data[2]; unsigned int size[2]; };  // [1] = with fog")
    lines.append("inline constexpr SpecShader kSpecShaders[] = {")
    for i, (words, plain, fogged) in enumerate(specs):
        lines.append("    {0x%016xull, %d, {%s}, {kDksh_spec_%d, kDksh_spec_%d_fog}, {%d, %d}}," % (
            key_hash(words), len(words), ", ".join("0x%x" % w for w in words), i, i, len(plain), len(fogged)))
    if not specs:
        lines.append("    {0, 0, {0}, {nullptr, nullptr}, {0, 0}},")
    lines.append("};")
    lines.append("inline constexpr unsigned int kSpecShaderCount = %d;" % len(specs))
    lines.append("")
    sys.stderr.write("embed_shaders: %d specialised TEV shaders, %d bytes of DKSH\n" % (len(specs), spec_total))
    lines.append("}  // namespace fepor_nx")
    lines.append("")
    with open(out_header, "w") as f:
        f.write("\n".join(lines))
    sys.stderr.write("embed_shaders: %d shaders, %d bytes of DKSH\n" % (len(jobs), total))


if __name__ == "__main__":
    main()
