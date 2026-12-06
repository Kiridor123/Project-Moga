#!/usr/bin/env python3
"""
Source Filmmaker (.mdl/.vvd/.dx90.vtx + .vtf/.vmt) -> glTF 2.0 (.glb) converter
for Project Moga (Monster Hunter Tri Recomp) custom character skins.

Supports:
  - Single or multi-MDL merging (e.g., base body .mdl + outfit .mdl sharing a rig)
  - MDL v44..v49 skeletons, skin families (--skin), bodyparts (--bodyparts), meshes
  - Smart bone collapsing for rigs > 120 bones (collapses facial/finger/twist helper
    bones onto their main skeletal ancestors so GPU skinning stays <= 128 bones)
  - VVD v4 vertex buffers + fixup tables
  - VTX v7 (25/27-byte standard and 33/35-byte SFM v49 strip headers)
  - VTF v7.1..v7.5 textures (DXT1, DXT3, DXT5, RGBA8888, BGRA8888, RGB888) + optional resize
  - Automatic coordinate conversion: Source (Z-up, -Y forward) -> glTF 2.0 (+Y up, +Z forward)
"""

import argparse
import io
import json
import math
import os
import re
import struct
from PIL import Image


# =============================================================================
# Linear algebra helpers
# =============================================================================

def mat4_identity():
    return [
        [1.0, 0.0, 0.0, 0.0],
        [0.0, 1.0, 0.0, 0.0],
        [0.0, 0.0, 1.0, 0.0],
        [0.0, 0.0, 0.0, 1.0],
    ]


def mat4_mul(a, b):
    out = [[0.0] * 4 for _ in range(4)]
    for r in range(4):
        for c in range(4):
            out[r][c] = (
                a[r][0] * b[0][c]
                + a[r][1] * b[1][c]
                + a[r][2] * b[2][c]
                + a[r][3] * b[3][c]
            )
    return out


def mat4_inv_rigid_or_affine(m):
    a, b, c, tx = m[0]
    d, e, f, ty = m[1]
    g, h, i, tz = m[2]
    det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g)
    if abs(det) < 1e-12:
        return mat4_identity()
    inv_d = 1.0 / det
    r00 = (e * i - f * h) * inv_d
    r01 = (c * h - b * i) * inv_d
    r02 = (b * f - c * e) * inv_d
    r10 = (f * g - d * i) * inv_d
    r11 = (a * i - c * g) * inv_d
    r12 = (c * d - a * f) * inv_d
    r20 = (d * h - e * g) * inv_d
    r21 = (b * g - a * h) * inv_d
    r22 = (a * e - b * d) * inv_d
    nx = -(r00 * tx + r01 * ty + r02 * tz)
    ny = -(r10 * tx + r11 * ty + r12 * tz)
    nz = -(r20 * tx + r21 * ty + r22 * tz)
    return [
        [r00, r01, r02, nx],
        [r10, r11, r12, ny],
        [r20, r21, r22, nz],
        [0.0, 0.0, 0.0, 1.0],
    ]


def mat4_to_col_major(m):
    return [m[r][c] for c in range(4) for r in range(4)]


def mat3_to_quat(m):
    m00, m01, m02 = m[0][0], m[0][1], m[0][2]
    m10, m11, m12 = m[1][0], m[1][1], m[1][2]
    m20, m21, m22 = m[2][0], m[2][1], m[2][2]

    def norm_col(x, y, z):
        l = math.sqrt(x * x + y * y + z * z)
        return (x / l, y / l, z / l) if l > 1e-10 else (0.0, 0.0, 0.0)

    m00, m10, m20 = norm_col(m00, m10, m20)
    m01, m11, m21 = norm_col(m01, m11, m21)
    m02, m12, m22 = norm_col(m02, m12, m22)

    tr = m00 + m11 + m22
    if tr > 0.0:
        s = math.sqrt(tr + 1.0) * 2.0
        w = 0.25 * s
        x = (m21 - m12) / s
        y = (m02 - m20) / s
        z = (m10 - m01) / s
    elif m00 > m11 and m00 > m22:
        s = math.sqrt(1.0 + m00 - m11 - m22) * 2.0
        w = (m21 - m12) / s
        x = 0.25 * s
        y = (m01 + m10) / s
        z = (m02 + m20) / s
    elif m11 > m22:
        s = math.sqrt(1.0 + m11 - m00 - m22) * 2.0
        w = (m02 - m20) / s
        x = (m01 + m10) / s
        y = 0.25 * s
        z = (m12 + m21) / s
    else:
        s = math.sqrt(1.0 + m22 - m00 - m11) * 2.0
        w = (m10 - m01) / s
        x = (m02 + m20) / s
        y = (m12 + m21) / s
        z = 0.25 * s

    l = math.sqrt(x * x + y * y + z * z + w * w)
    if l < 1e-10:
        return [0.0, 0.0, 0.0, 1.0]
    return [x / l, y / l, z / l, w / l]


def decompose_trs(m):
    tx, ty, tz = m[0][3], m[1][3], m[2][3]
    sx = math.sqrt(m[0][0] ** 2 + m[1][0] ** 2 + m[2][0] ** 2)
    sy = math.sqrt(m[0][1] ** 2 + m[1][1] ** 2 + m[2][1] ** 2)
    sz = math.sqrt(m[0][2] ** 2 + m[1][2] ** 2 + m[2][2] ** 2)
    q = mat3_to_quat(m)
    return [tx, ty, tz], q, [sx, sy, sz]


# =============================================================================
# VTF Decoder (DXT1, DXT3, DXT5, RGBA8888, BGRA8888, RGB888) -> PNG bytes
# =============================================================================

def _rgb565(c):
    r = ((c >> 11) & 31) * 255 // 31
    g = ((c >> 5) & 63) * 255 // 63
    b = (c & 31) * 255 // 31
    return r, g, b


def _decode_dxt_block_colors(c0, c1, is_dxt1):
    r0, g0, b0 = _rgb565(c0)
    r1, g1, b1 = _rgb565(c1)
    if (not is_dxt1) or c0 > c1:
        c2 = ((2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3, 255)
        c3 = ((r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3, 255)
    else:
        c2 = ((r0 + r1) // 2, (g0 + g1) // 2, (b0 + b1) // 2, 255)
        c3 = (0, 0, 0, 0)
    return ((r0, g0, b0, 255), (r1, g1, b1, 255), c2, c3)


def _vtf_mip_size(w, h, fmt):
    bw = max(1, (w + 3) // 4)
    bh = max(1, (h + 3) // 4)
    if fmt in (13, 20):
        return bw * bh * 8
    if fmt in (14, 15):
        return bw * bh * 16
    if fmt in (0, 1, 12, 16):
        return w * h * 4
    if fmt in (2, 3):
        return w * h * 3
    raise ValueError(f"Unsupported VTF format {fmt}")


def decode_vtf_to_png_bytes(vtf_path, max_tex=2048, eye_mode=None):
    with open(vtf_path, "rb") as f:
        data = f.read()

    sig, v1, v2, hdr_sz, w, h, flags, frames, first_f = struct.unpack_from("<4sIIIHHIIH", data, 0)
    if sig != b"VTF\x00":
        raise ValueError(f"Invalid VTF signature in {vtf_path}")
    fmt, mips, lr_fmt, lr_w, lr_h = struct.unpack_from("<iBiBB", data, 52)

    # Pick highest mip <= max_tex if mipmaps are present (much faster than decoding 4K!)
    # In VTF, mips are stored smallest -> largest at the end of the file.
    mip_list = []
    mw, mh = w, h
    for _ in range(max(1, mips)):
        mip_list.append((mw, mh, _vtf_mip_size(mw, mh, fmt)))
        mw = max(1, mw // 2)
        mh = max(1, mh // 2)

    # Walk backwards from end of file (largest mip is last)
    chosen_w, chosen_h, chosen_off = w, h, len(data) - mip_list[0][2]
    cursor = len(data)
    for mw, mh, msz in mip_list:
        cursor -= msz
        if cursor < hdr_sz:
            break
        chosen_w, chosen_h, chosen_off = mw, mh, cursor
        if max(mw, mh) <= max_tex:
            break

    w, h, offset = chosen_w, chosen_h, chosen_off
    rgba = bytearray(w * h * 4)

    if fmt == 15:  # DXT5
        bw = max(1, (w + 3) // 4)
        bh = max(1, (h + 3) // 4)
        pos = offset
        for by in range(bh):
            y_base = by * 4
            for bx in range(bw):
                x_base = bx * 4
                a0 = data[pos]
                a1 = data[pos + 1]
                abits = (
                    data[pos + 2]
                    | (data[pos + 3] << 8)
                    | (data[pos + 4] << 16)
                    | (data[pos + 5] << 24)
                    | (data[pos + 6] << 32)
                    | (data[pos + 7] << 40)
                )
                if a0 > a1:
                    alphas = (
                        a0, a1,
                        (6 * a0 + 1 * a1) // 7, (5 * a0 + 2 * a1) // 7,
                        (4 * a0 + 3 * a1) // 7, (3 * a0 + 4 * a1) // 7,
                        (2 * a0 + 5 * a1) // 7, (1 * a0 + 6 * a1) // 7,
                    )
                else:
                    alphas = (
                        a0, a1,
                        (4 * a0 + 1 * a1) // 5, (3 * a0 + 2 * a1) // 5,
                        (2 * a0 + 3 * a1) // 5, (1 * a0 + 4 * a1) // 5,
                        0, 255,
                    )
                c0, c1, cbits = struct.unpack_from("<HHI", data, pos + 8)
                colors = _decode_dxt_block_colors(c0, c1, False)
                pos += 16

                for py in range(4):
                    y = y_base + py
                    if y >= h:
                        break
                    row_off = y * w * 4
                    for px in range(4):
                        x = x_base + px
                        if x >= w:
                            break
                        idx = py * 4 + px
                        col = colors[(cbits >> (idx * 2)) & 3]
                        a = alphas[(abits >> (idx * 3)) & 7]
                        dst = row_off + x * 4
                        rgba[dst] = col[0]
                        rgba[dst + 1] = col[1]
                        rgba[dst + 2] = col[2]
                        rgba[dst + 3] = a

    elif fmt in (13, 20):  # DXT1
        bw = max(1, (w + 3) // 4)
        bh = max(1, (h + 3) // 4)
        pos = offset
        for by in range(bh):
            y_base = by * 4
            for bx in range(bw):
                x_base = bx * 4
                c0, c1, cbits = struct.unpack_from("<HHI", data, pos)
                colors = _decode_dxt_block_colors(c0, c1, True)
                pos += 8
                for py in range(4):
                    y = y_base + py
                    if y >= h:
                        break
                    row_off = y * w * 4
                    for px in range(4):
                        x = x_base + px
                        if x >= w:
                            break
                        col = colors[(cbits >> ((py * 4 + px) * 2)) & 3]
                        dst = row_off + x * 4
                        rgba[dst] = col[0]
                        rgba[dst + 1] = col[1]
                        rgba[dst + 2] = col[2]
                        rgba[dst + 3] = col[3]

    elif fmt == 14:  # DXT3
        bw = max(1, (w + 3) // 4)
        bh = max(1, (h + 3) // 4)
        pos = offset
        for by in range(bh):
            y_base = by * 4
            for bx in range(bw):
                x_base = bx * 4
                abits = struct.unpack_from("<Q", data, pos)[0]
                c0, c1, cbits = struct.unpack_from("<HHI", data, pos + 8)
                colors = _decode_dxt_block_colors(c0, c1, False)
                pos += 16
                for py in range(4):
                    y = y_base + py
                    if y >= h:
                        break
                    row_off = y * w * 4
                    for px in range(4):
                        x = x_base + px
                        if x >= w:
                            break
                        idx = py * 4 + px
                        col = colors[(cbits >> (idx * 2)) & 3]
                        a = ((abits >> (idx * 4)) & 0xF) * 17
                        dst = row_off + x * 4
                        rgba[dst] = col[0]
                        rgba[dst + 1] = col[1]
                        rgba[dst + 2] = col[2]
                        rgba[dst + 3] = a

    elif fmt == 0:
        rgba[:] = data[offset : offset + w * h * 4]
    elif fmt == 12:
        src = data[offset : offset + w * h * 4]
        for i in range(0, w * h * 4, 4):
            rgba[i] = src[i + 2]
            rgba[i + 1] = src[i + 1]
            rgba[i + 2] = src[i]
            rgba[i + 3] = src[i + 3]
    elif fmt == 2:
        src = data[offset : offset + w * h * 3]
        for i in range(w * h):
            rgba[i * 4] = src[i * 3]
            rgba[i * 4 + 1] = src[i * 3 + 1]
            rgba[i * 4 + 2] = src[i * 3 + 2]
            rgba[i * 4 + 3] = 255
    else:
        raise ValueError(f"Unsupported VTF format {fmt} in {vtf_path}")

    img = Image.frombytes("RGBA", (w, h), bytes(rgba))
    if eye_mode == "eyerefract":
        # Source EyeRefract stores cornea/parallax height in alpha (often 0 on the pupil); drop alpha!
        img = img.convert("RGB").convert("RGBA")
    elif eye_mode == "eyes":
        # Classic Source "eyes" shader composites $iris over white sclera if alpha < 255
        a_min, a_max = img.getchannel("A").getextrema()
        if a_min < 250 and a_max > 250:
            bg = Image.new("RGBA", img.size, (242, 240, 238, 255))
            img = Image.alpha_composite(bg, img)
        else:
            img = img.convert("RGB").convert("RGBA")

    if max(w, h) > max_tex:
        ratio = max_tex / float(max(w, h))
        nw, nh = max(1, int(round(w * ratio))), max(1, int(round(h * ratio)))
        img = img.resize((nw, nh), Image.LANCZOS)
        w, h = nw, nh

    buf = io.BytesIO()
    img.save(buf, format="PNG", optimize=True)
    return buf.getvalue(), w, h


# =============================================================================
# VMT Parser & Source EyeRefract/Eyes Projection Helpers
# =============================================================================

def parse_vmt(vmt_path):
    info = {
        "shader": "",
        "basetexture": None,
        "iris": None,
        "is_eye": False,
        "eye_mode": None,
        "translucent": False,
        "alphatest": False,
        "alphatestreference": 0.45,
        "nocull": False,
        "color2": [1.0, 1.0, 1.0],
    }
    if not os.path.isfile(vmt_path):
        return info
    with open(vmt_path, "r", errors="replace") as f:
        for raw_line in f:
            line = raw_line.split("//", 1)[0].strip()
            if not line:
                continue
            if not info["shader"] and "{" not in line and "}" not in line and not line.startswith("$"):
                tok = line.split()[0].strip('"').lower()
                if tok:
                    info["shader"] = tok
                    continue
            m = re.match(r'^"?\$?([A-Za-z0-9_]+)"?\s+"?([^"]+)"?', line)
            if not m:
                continue
            key = m.group(1).lower()
            val = m.group(2).strip().strip('"')
            if key == "basetexture":
                bt = val.replace("\\", "/")
                if bt.lower().endswith(".vtf"):
                    bt = bt[:-4]
                info["basetexture"] = bt
            elif key == "iris":
                ir = val.replace("\\", "/")
                if ir.lower().endswith(".vtf"):
                    ir = ir[:-4]
                info["iris"] = ir
            elif key == "translucent":
                info["translucent"] = val not in ("0", "false", "")
            elif key == "alphatest":
                info["alphatest"] = val not in ("0", "false", "")
            elif key == "alphatestreference":
                try:
                    info["alphatestreference"] = float(val)
                except ValueError:
                    pass
            elif key == "nocull":
                info["nocull"] = val not in ("0", "false", "")
            elif key == "color2":
                nums = re.findall(r"[0-9]+(?:\.[0-9]+)?", val)
                if len(nums) >= 3:
                    info["color2"] = [min(1.25, float(nums[k])) for k in range(3)]

    if info["shader"] in ("eyerefract", "eyes") or info["iris"]:
        info["is_eye"] = True
        info["eye_mode"] = "eyerefract" if info["shader"] == "eyerefract" else "eyes"
        if info["iris"]:
            info["basetexture"] = info["iris"]
        info["translucent"] = False
        info["alphatest"] = False
    return info


def resolve_mesh_eyeball(model, mesh, vvd_verts):
    """Return the Source mstudioeyeball_t info dict for an eyeball mesh."""
    eyeballs = model.get("eyeballs", [])
    mtype = mesh.get("material_type", 0)
    mparam = mesh.get("material_param", -1)
    if mtype == 1 and 0 <= mparam < len(eyeballs):
        return eyeballs[mparam]

    base_v = model["vertex_base"] + mesh["vert_offset"]
    nv = max(1, mesh["num_verts"])
    xs = [vvd_verts[base_v + k][0][0] for k in range(nv)]
    ys = [vvd_verts[base_v + k][0][1] for k in range(nv)]
    zs = [vvd_verts[base_v + k][0][2] for k in range(nv)]
    cx = (min(xs) + max(xs)) * 0.5
    cy = (min(ys) + max(ys)) * 0.5
    cz = (min(zs) + max(zs)) * 0.5
    if eyeballs:
        return min(
            eyeballs,
            key=lambda eb: (eb["org"][0] - cx) ** 2 + (eb["org"][1] - cy) ** 2 + (eb["org"][2] - cz) ** 2,
        )
    rad = max(0.25, (max(xs) - min(xs)) * 0.5)
    return {"org": (cx, cy, cz), "radius": rad, "iris_scale": 1.0 / rad}


def project_eye_uv(pos_src, eyeball, eye_mode):
    """Exact Source Engine procedural iris UV projection onto an eyeball sphere."""
    org = eyeball["org"]
    rad = max(0.1, float(eyeball.get("radius", 0.5)))
    iris_scale = float(eyeball.get("iris_scale", 1.6))
    if iris_scale <= 1e-4:
        iris_scale = 1.6
    dx = pos_src[0] - org[0]
    dy = pos_src[1] - org[1]
    dz = pos_src[2] - org[2]
    # Character faces -Y in Source space; back half of eyeball clamps to sclera edge
    if dy > rad * 0.25:
        return (0.02, 0.02)
    uv_scale = (0.5 * iris_scale) if eye_mode == "eyerefract" else iris_scale
    u = 0.5 + dx * uv_scale
    v = 0.5 - dz * uv_scale
    return (max(0.01, min(0.99, u)), max(0.01, min(0.99, v)))


# =============================================================================
# MDL / VVD / VTX Parser
# =============================================================================

def read_cstr(data, offset):
    end = data.index(b"\0", offset)
    return data[offset:end].decode("ascii", errors="replace")


def parse_mdl(mdl_path):
    with open(mdl_path, "rb") as f:
        mdl = f.read()

    sig, version = struct.unpack_from("<4si", mdl, 0)
    if sig != b"IDST":
        raise ValueError(f"Invalid MDL signature: {sig}")

    num_bones, bone_off = struct.unpack_from("<ii", mdl, 156)
    num_tex, tex_off = struct.unpack_from("<ii", mdl, 204)
    num_texdirs, texdir_off = struct.unpack_from("<ii", mdl, 212)
    num_skinref, num_skinfam, skin_off = struct.unpack_from("<iii", mdl, 220)
    num_bp, bp_off = struct.unpack_from("<ii", mdl, 232)

    bones = []
    for i in range(num_bones):
        off = bone_off + i * 216
        name_idx, parent = struct.unpack_from("<ii", mdl, off)
        name = read_cstr(mdl, off + name_idx)
        p2b = struct.unpack_from("<12f", mdl, off + 96)
        p2b_m4 = [
            [p2b[0], p2b[1], p2b[2], p2b[3]],
            [p2b[4], p2b[5], p2b[6], p2b[7]],
            [p2b[8], p2b[9], p2b[10], p2b[11]],
            [0.0, 0.0, 0.0, 1.0],
        ]
        bones.append({"index": i, "name": name, "parent": parent, "poseToBone": p2b_m4})

    textures = []
    for i in range(num_tex):
        off = tex_off + i * 64
        name_idx, = struct.unpack_from("<i", mdl, off)
        textures.append(read_cstr(mdl, off + name_idx))

    texdirs = []
    for i in range(num_texdirs):
        str_off, = struct.unpack_from("<i", mdl, texdir_off + i * 4)
        texdirs.append(read_cstr(mdl, str_off).replace("\\", "/").strip("/"))

    skin_families = []
    for sf in range(max(1, num_skinfam)):
        if num_skinref > 0 and skin_off + (sf + 1) * num_skinref * 2 <= len(mdl):
            skin_families.append(list(struct.unpack_from(f"<{num_skinref}h", mdl, skin_off + sf * num_skinref * 2)))
        else:
            skin_families.append(list(range(len(textures))))

    bodyparts = []
    for i in range(num_bp):
        off = bp_off + i * 16
        name_idx, num_models, base, model_off = struct.unpack_from("<iiii", mdl, off)
        bp_name = read_cstr(mdl, off + name_idx)
        models = []
        for m in range(num_models):
            moff = off + model_off + m * 148
            mname = mdl[moff : moff + 64].split(b"\0", 1)[0].decode("ascii", errors="replace")
            num_meshes, mesh_off, num_verts, vert_idx = struct.unpack_from("<iiii", mdl, moff + 72)
            num_eyes, eye_off = struct.unpack_from("<ii", mdl, moff + 100)
            v_base = vert_idx // 48
            eyeballs = []
            if num_eyes > 0 and eye_off > 0 and moff + eye_off + num_eyes * 172 <= len(mdl):
                for ei in range(num_eyes):
                    eo = moff + eye_off + ei * 172
                    bone, ox, oy, oz, zoff, rad, ux, uy, uz, fx, fy, fz, tex, u1, iris_scale = struct.unpack_from(
                        "<i3fff3f3fiif", mdl, eo + 4
                    )
                    if 0 <= bone < len(bones):
                        b2p = mat4_inv_rigid_or_affine(bones[bone]["poseToBone"])
                        wx = b2p[0][0] * ox + b2p[0][1] * oy + b2p[0][2] * oz + b2p[0][3]
                        wy = b2p[1][0] * ox + b2p[1][1] * oy + b2p[1][2] * oz + b2p[1][3]
                        wz = b2p[2][0] * ox + b2p[2][1] * oy + b2p[2][2] * oz + b2p[2][3]
                    else:
                        wx, wy, wz = ox, oy, oz
                    eyeballs.append({"org": (wx, wy, wz), "radius": rad, "iris_scale": iris_scale, "bone": bone})
            meshes = []
            for ms in range(num_meshes):
                msoff = moff + mesh_off + ms * 116
                mat_idx, model_idx, ms_nv, ms_voff = struct.unpack_from("<iiii", mdl, msoff)
                mtype, mparam = struct.unpack_from("<ii", mdl, msoff + 24)
                meshes.append({
                    "material": mat_idx,
                    "num_verts": ms_nv,
                    "vert_offset": ms_voff,
                    "material_type": mtype,
                    "material_param": mparam,
                })
            models.append({
                "name": mname,
                "vertex_base": v_base,
                "num_verts": num_verts,
                "meshes": meshes,
                "eyeballs": eyeballs,
            })
        bodyparts.append({"name": bp_name, "models": models})

    return {
        "version": version,
        "bones": bones,
        "textures": textures,
        "texdirs": texdirs,
        "skin_families": skin_families,
        "bodyparts": bodyparts,
    }


def parse_vvd(vvd_path):
    with open(vvd_path, "rb") as f:
        vvd = f.read()

    sig, version = struct.unpack_from("<4si", vvd, 0)
    if sig != b"IDSV":
        raise ValueError(f"Invalid VVD signature: {sig}")
    lod0_verts, = struct.unpack_from("<i", vvd, 16)
    num_fixups, fixup_off, vert_off, tang_off = struct.unpack_from("<iiii", vvd, 48)

    raw_verts = []
    if num_fixups > 0:
        for i in range(num_fixups):
            lod, src_vid, count = struct.unpack_from("<iii", vvd, fixup_off + i * 12)
            if lod >= 0:
                for k in range(count):
                    raw_verts.append(vert_off + (src_vid + k) * 48)
    else:
        for i in range(lod0_verts):
            raw_verts.append(vert_off + i * 48)

    verts = []
    for off in raw_verts:
        w0, w1, w2, b0, b1, b2, nb, px, py, pz, nx, ny, nz, u, v = struct.unpack_from("<3f4B3f3f2f", vvd, off)
        verts.append(((px, py, pz), (nx, ny, nz), (u, v), (b0, b1, b2, nb), (w0, w1, w2)))
    return verts


def parse_vtx_triangles(vtx_path, mdl_info):
    with open(vtx_path, "rb") as f:
        vtx = f.read()

    ver, vcs, mbps, mbpt, mbpv, csum, nlods, mrl_off, num_bp, bp_off = struct.unpack_from("<iiHHiiiiii", vtx, 0)
    sg_stride = 33 if mdl_info["version"] >= 49 else 25
    st_stride = 35 if mdl_info["version"] >= 49 else 27

    result = []
    for bpi in range(num_bp):
        bpo = bp_off + bpi * 8
        num_m, m_off = struct.unpack_from("<ii", vtx, bpo)
        mo = bpo + m_off
        bp_models = []
        for mi in range(num_m):
            m_pos = mo + mi * 8
            num_lods, lod_off = struct.unpack_from("<ii", vtx, m_pos)
            if num_lods == 0:
                bp_models.append([])
                continue
            lo = m_pos + lod_off
            num_meshes, mesh_off, _ = struct.unpack_from("<iif", vtx, lo)
            model_meshes = []
            for msi in range(num_meshes):
                ms_pos = lo + mesh_off + msi * 9
                num_sg, sg_off, _ = struct.unpack_from("<iiB", vtx, ms_pos)
                sgo = ms_pos + sg_off
                tris = []
                for sgi in range(num_sg):
                    sg_pos = sgo + sgi * sg_stride
                    nv, vo, ni, io, ns, so, _ = struct.unpack_from("<iiiiiiB", vtx, sg_pos)
                    v_base = sg_pos + vo
                    i_base = sg_pos + io
                    orig_ids = [struct.unpack_from("<H", vtx, v_base + vi * 9 + 4)[0] for vi in range(nv)]
                    indices = struct.unpack_from(f"<{ni}H", vtx, i_base)
                    for si in range(ns):
                        st_pos = sg_pos + so + si * st_stride
                        st_ni, st_io, st_nv, st_vo, st_nb, st_flags, _, _ = struct.unpack_from("<iiiihBii", vtx, st_pos)
                        if st_flags & 1:
                            for k in range(0, st_ni - 2, 3):
                                a = orig_ids[indices[st_io + k]]
                                b = orig_ids[indices[st_io + k + 1]]
                                c = orig_ids[indices[st_io + k + 2]]
                                if a != b and b != c and c != a:
                                    tris.append((a, b, c))
                        elif st_flags & 2:
                            for k in range(st_ni - 2):
                                i0 = orig_ids[indices[st_io + k]]
                                i1 = orig_ids[indices[st_io + k + 1]]
                                i2 = orig_ids[indices[st_io + k + 2]]
                                if i0 == i1 or i1 == i2 or i2 == i0:
                                    continue
                                tris.append((i0, i2, i1) if (k & 1) else (i0, i1, i2))
                model_meshes.append(tris)
            bp_models.append(model_meshes)
        result.append(bp_models)
    return result


# =============================================================================
# Bone Pruning & Skeleton Merging (keeps rigs <= 120 bones cleanly!)
# =============================================================================

def should_keep_bone(name):
    low = name.lower()
    # Always reject facial micro-bones, finger segments, and corrective/twist helpers during pruning
    bad_modifiers = (
        "twist", "_rig", "finger", "thumb", "index", "middle", "ring", "pinky", "little",
        "carpal", "bend", "helper", "tweak", "corrective", "adj", "pad", "ik_", "_ik", "ctrl",
        "jaw", "chin", "mouth", "lip", "cheek", "brow", "eyelid", "eyeball", "eyefold", "eye_", "_eye", "eye ",
        "nose", "nostril", "forehead", "tongue", "teeth", "earring", "earlobe", "_ear", "ear_", " ear",
        "breast", "boob", "bust", "nipple", "butt", "glute", "genital",
        "toe00", "toe01", "toe10", "toe20", "toe30", "toe40",
    )
    if any(b in low for b in bad_modifiers):
        return False

    # Core humanoid limbs, spine, neck, head, feet & toes are ALWAYS kept
    core_exact_tokens = (
        "pelvis", "hips", "spine", "chest", "waist", "torso", "neck", "head",
        "clavicle", "collar", "shoulder", "upperarm", "upper_arm", "forearm", "lowerarm", "lower_arm",
        "leftarm", "rightarm", "elbow", "wrist", "hand",
        "thigh", "upleg", "upperleg", "upper_leg", "calf", "shin", "knee", "lowerleg", "lower_leg",
        "ankle", "foot", "toe",
    )
    if any(t in low for t in core_exact_tokens):
        return True
    if "skirt" in low and "ribbon" not in low:
        return True
    if low in ("root", "root ground", "root hips", "genesis3female", "hip", "bip_hip_l", "bip_hip_r"):
        return True
    return False


def normalize_exported_bone_name(name):
    # Ensure ValveBiped.Bip01_Spine4 maps to Chest in MH3's custom_skins.cpp!
    low = name.lower()
    if low.endswith("spine4"):
        return "bip_spine_3"
    if low == "hip":
        return "root_hip"
    return name


def build_merged_skeleton(entries, max_bones=115):
    """
    Merge skeletons from one or more MDL entries.
    If total distinct bones > max_bones, prune micro-bones by collapsing each dropped bone
    onto its nearest kept ancestor.
    Returns: (merged_bones_list, per_entry_bone_remap_list)
    """
    # Collect all distinct bones by name (first occurrence defines bind matrix)
    all_names = []
    name_to_raw = {}
    for e in entries:
        for b in e["mdl"]["bones"]:
            if b["name"] not in name_to_raw:
                name_to_raw[b["name"]] = (b, e["mdl"]["bones"])
                all_names.append(b["name"])

    prune = len(all_names) > max_bones
    kept_names = []
    kept_set = set()
    for nm in all_names:
        if (not prune) or should_keep_bone(nm):
            kept_names.append(nm)
            kept_set.add(nm)
    if not kept_names:
        kept_names = [all_names[0]]
        kept_set = {all_names[0]}

    # Ensure root of every kept bone's chain is also kept
    def find_kept_parent_name(bone_idx, bone_list):
        p = bone_list[bone_idx]["parent"]
        guard = 0
        while p >= 0 and guard < 256:
            guard += 1
            pnm = bone_list[p]["name"]
            if pnm in kept_set:
                return pnm
            p = bone_list[p]["parent"]
        return None

    kept_idx_by_name = {nm: i for i, nm in enumerate(kept_names)}
    merged_bones = []
    for i, nm in enumerate(kept_names):
        b, blist = name_to_raw[nm]
        pnm = find_kept_parent_name(b["index"], blist)
        p_idx = kept_idx_by_name[pnm] if pnm is not None else -1
        merged_bones.append({
            "index": i,
            "raw_name": nm,
            "name": normalize_exported_bone_name(nm),
            "parent": p_idx,
            "poseToBone": b["poseToBone"],
        })

    # Build remap table per input MDL: raw_bone_idx -> merged_bone_idx
    remaps = []
    for e in entries:
        blist = e["mdl"]["bones"]
        rm = []
        for b in blist:
            if b["name"] in kept_idx_by_name:
                rm.append(kept_idx_by_name[b["name"]])
            else:
                pnm = find_kept_parent_name(b["index"], blist)
                rm.append(kept_idx_by_name[pnm] if pnm is not None else 0)
        remaps.append(rm)

    return merged_bones, remaps


# =============================================================================
# glTF 2.0 (.glb) Builder
# =============================================================================

def find_case_insensitive(base_dir, rel_path):
    parts = [p for p in rel_path.replace("\\", "/").split("/") if p]
    cur = base_dir
    for p in parts:
        if not os.path.isdir(cur):
            return None
        direct = os.path.join(cur, p)
        if os.path.exists(direct):
            cur = direct
            continue
        p_low = p.lower()
        found = None
        for entry in os.listdir(cur):
            if entry.lower() == p_low:
                found = os.path.join(cur, entry)
                break
        if not found:
            return None
        cur = found
    return cur


def build_glb_multi(entries, root_dir, out_glb, skin_idx=0, target_height=1.68, max_tex=2048, skip_mats=()):
    skip_mats_low = {s.lower() for s in skip_mats}

    # Global Z bounding box across all selected meshes so height & ground level match accurately
    min_z, max_z = 1e9, -1e9
    for e in entries:
        mdl_info = e["mdl"]
        vvd_verts = e["vvd"]
        sel = e["sel"]
        for bpi, bp in enumerate(mdl_info["bodyparts"]):
            sm = sel.get(bpi, 0)
            if sm < 0 or sm >= len(bp["models"]):
                continue
            model = bp["models"][sm]
            for mesh in model["meshes"]:
                base_v = model["vertex_base"] + mesh["vert_offset"]
                for k in range(mesh["num_verts"]):
                    z = vvd_verts[base_v + k][0][2]
                    if z < min_z:
                        min_z = z
                    if z > max_z:
                        max_z = z

    src_height = max(1e-3, max_z - min_z)
    scale = target_height / src_height

    def xform_pos(p):
        return (p[0] * scale, (p[2] - min_z) * scale, -p[1] * scale)

    def xform_nrm(n):
        nx, ny, nz = n[0], n[2], -n[1]
        l = math.sqrt(nx * nx + ny * ny + nz * nz)
        return (nx / l, ny / l, nz / l) if l > 1e-8 else (0.0, 1.0, 0.0)

    bones, bone_remaps = build_merged_skeleton(entries, max_bones=115)

    R_x90 = [
        [1.0, 0.0, 0.0, 0.0],
        [0.0, 0.0, 1.0, 0.0],
        [0.0, -1.0, 0.0, 0.0],
        [0.0, 0.0, 0.0, 1.0],
    ]
    global_bind = []
    inv_bind = []
    for b in bones:
        b2p_src = mat4_inv_rigid_or_affine(b["poseToBone"])
        gb = mat4_mul(R_x90, b2p_src)
        gb[0][3] = b2p_src[0][3] * scale
        gb[1][3] = (b2p_src[2][3] - min_z) * scale
        gb[2][3] = -b2p_src[1][3] * scale
        global_bind.append(gb)
        inv_bind.append(mat4_inv_rigid_or_affine(gb))

    bin_data = bytearray()
    buffer_views = []
    accessors = []

    def add_buffer_view(raw_bytes, target=None):
        while len(bin_data) % 4 != 0:
            bin_data.append(0)
        offset = len(bin_data)
        bin_data.extend(raw_bytes)
        bv = {"buffer": 0, "byteOffset": offset, "byteLength": len(raw_bytes)}
        if target is not None:
            bv["target"] = target
        idx = len(buffer_views)
        buffer_views.append(bv)
        return idx

    def add_accessor(bv_idx, comp_type, count, acc_type, min_v=None, max_v=None):
        acc = {"bufferView": bv_idx, "componentType": comp_type, "count": count, "type": acc_type}
        if min_v is not None:
            acc["min"] = min_v
        if max_v is not None:
            acc["max"] = max_v
        idx = len(accessors)
        accessors.append(acc)
        return idx

    materials_dir = os.path.join(root_dir, "materials")
    tex_png_cache = {}
    images = []
    textures = []
    materials = []
    mat_name_to_idx = {}
    mat_name_to_vmt = {}

    def get_or_create_material(mat_name, texdirs, entry_root=None):
        mat_dir = os.path.join(entry_root or root_dir, "materials")
        mat_low = mat_name.lower()
        key = (mat_dir.lower(), mat_low)
        if key in mat_name_to_idx:
            return mat_name_to_idx[key], mat_name_to_vmt[key]
        vmt_info = {
            "shader": "", "basetexture": None, "iris": None, "is_eye": False, "eye_mode": None,
            "translucent": False, "alphatest": False,
            "alphatestreference": 0.45, "nocull": False, "color2": [1.0, 1.0, 1.0],
        }
        for td in texdirs:
            vmt_path = find_case_insensitive(mat_dir, f"{td}/{mat_name}.vmt")
            if vmt_path:
                vmt_info = parse_vmt(vmt_path)
                break

        tex_idx = None
        if vmt_info["basetexture"]:
            vtf_path = find_case_insensitive(mat_dir, vmt_info["basetexture"] + ".vtf")
            if vtf_path:
                cache_key = (vtf_path, vmt_info["eye_mode"])
                if cache_key not in tex_png_cache:
                    png_bytes, tw, th = decode_vtf_to_png_bytes(
                        vtf_path, max_tex=max_tex, eye_mode=vmt_info["eye_mode"]
                    )
                    bv = add_buffer_view(png_bytes)
                    img_idx = len(images)
                    images.append({"bufferView": bv, "mimeType": "image/png", "name": os.path.basename(vtf_path)})
                    tex_idx = len(textures)
                    textures.append({"sampler": 0, "source": img_idx})
                    tex_png_cache[cache_key] = tex_idx
                    print(f"  [TEX] {os.path.basename(vtf_path)} ({tw}x{th}) -> {len(png_bytes)//1024} KB PNG")
                else:
                    tex_idx = tex_png_cache[cache_key]

        c2 = vmt_info["color2"]
        mat_def = {
            "name": mat_name,
            "pbrMetallicRoughness": {
                "baseColorFactor": [c2[0], c2[1], c2[2], 1.0],
                "metallicFactor": 0.0,
                "roughnessFactor": 0.72,
            },
            "doubleSided": bool(
                vmt_info["nocull"] or vmt_info["translucent"] or vmt_info["alphatest"]
                or any(k in mat_low for k in ("suit", "clothes", "hair", "feather", "skirt", "visor"))
            ),
        }
        if tex_idx is not None:
            mat_def["pbrMetallicRoughness"]["baseColorTexture"] = {"index": tex_idx}
        if vmt_info["translucent"] or vmt_info["alphatest"]:
            mat_def["alphaMode"] = "MASK"
            mat_def["alphaCutoff"] = float(vmt_info["alphatestreference"])

        idx = len(materials)
        materials.append(mat_def)
        mat_name_to_idx[key] = idx
        mat_name_to_vmt[key] = vmt_info
        return idx, vmt_info

    mat_buckets = {}

    for ei, e in enumerate(entries):
        mdl_info = e["mdl"]
        vvd_verts = e["vvd"]
        vtx_tris = e["vtx"]
        sel = e["sel"]
        bremap = bone_remaps[ei]

        sf = mdl_info["skin_families"][min(skin_idx, len(mdl_info["skin_families"]) - 1)]

        for bpi, bp in enumerate(mdl_info["bodyparts"]):
            sel_m = sel.get(bpi, 0)
            if sel_m < 0 or sel_m >= len(bp["models"]):
                continue
            model = bp["models"][sel_m]
            if not model["meshes"]:
                continue
            vtx_model_meshes = vtx_tris[bpi][sel_m]
            for msi, mesh in enumerate(model["meshes"]):
                if msi >= len(vtx_model_meshes):
                    continue
                tris = vtx_model_meshes[msi]
                if not tris:
                    continue
                raw_mat_idx = mesh["material"]
                mapped_tex_idx = sf[raw_mat_idx] if raw_mat_idx < len(sf) else raw_mat_idx
                mat_name = mdl_info["textures"][mapped_tex_idx]
                if mat_name.lower() in skip_mats_low:
                    continue

                out_mat_idx, vmt_info = get_or_create_material(mat_name, mdl_info["texdirs"], e.get("root", root_dir))
                if out_mat_idx not in mat_buckets:
                    mat_buckets[out_mat_idx] = {"verts": [], "vmap": {}, "tris": []}
                bucket = mat_buckets[out_mat_idx]
                base_v = model["vertex_base"] + mesh["vert_offset"]
                eyeball = resolve_mesh_eyeball(model, mesh, vvd_verts) if vmt_info["is_eye"] else None
                eye_mode = vmt_info["eye_mode"]

                def get_or_add(orig_local_id):
                    vkey = (ei, bpi, msi, base_v + orig_local_id) if eyeball is not None else (ei, base_v + orig_local_id)
                    if vkey in bucket["vmap"]:
                        return bucket["vmap"][vkey]
                    pos, nrm, uv, bones_raw, weights_raw = vvd_verts[base_v + orig_local_id]
                    if eyeball is not None:
                        uv = project_eye_uv(pos, eyeball, eye_mode)
                    gp = xform_pos(pos)
                    gn = xform_nrm(nrm)
                    b0, b1, b2, nb = bones_raw
                    w0, w1, w2 = weights_raw

                    # Remap and merge duplicate collapsed bones
                    acc_bw = {}
                    for bi, wi in ((b0, w0 if nb >= 1 else 0.0), (b1, w1 if nb >= 2 else 0.0), (b2, w2 if nb >= 3 else 0.0)):
                        if wi > 1e-6 and bi < len(bremap):
                            mb = bremap[bi]
                            acc_bw[mb] = acc_bw.get(mb, 0.0) + wi
                    items = sorted(acc_bw.items(), key=lambda kv: -kv[1])[:4]
                    wsum = sum(w for _, w in items)
                    bs = [0, 0, 0, 0]
                    ws = [0.0, 0.0, 0.0, 0.0]
                    if wsum > 1e-6:
                        for k, (mb, mw) in enumerate(items):
                            bs[k] = mb
                            ws[k] = mw / wsum
                    else:
                        ws[0] = 1.0

                    idx = len(bucket["verts"])
                    bucket["verts"].append((gp, gn, uv, bs, ws))
                    bucket["vmap"][vkey] = idx
                    return idx

                pos_votes = 0
                neg_votes = 0
                mapped_tris = []
                for a, b, c in tris:
                    ia = get_or_add(a)
                    ib = get_or_add(b)
                    ic = get_or_add(c)
                    mapped_tris.append((ia, ib, ic))
                    if len(mapped_tris) <= 200:
                        p0 = bucket["verts"][ia][0]
                        p1 = bucket["verts"][ib][0]
                        p2 = bucket["verts"][ic][0]
                        n0 = bucket["verts"][ia][1]
                        e1 = (p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2])
                        e2 = (p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2])
                        cx = e1[1] * e2[2] - e1[2] * e2[1]
                        cy = e1[2] * e2[0] - e1[0] * e2[2]
                        cz = e1[0] * e2[1] - e1[1] * e2[0]
                        if cx * n0[0] + cy * n0[1] + cz * n0[2] >= 0:
                            pos_votes += 1
                        else:
                            neg_votes += 1

                flip = neg_votes > pos_votes
                for ia, ib, ic in mapped_tris:
                    bucket["tris"].append((ia, ic, ib) if flip else (ia, ib, ic))

    ordered_mats = sorted(
        mat_buckets.keys(),
        key=lambda mi: (1 if materials[mi].get("alphaMode") == "MASK" else 0, mi),
    )

    primitives = []
    total_verts = 0
    total_tris = 0
    for mat_idx in ordered_mats:
        bucket = mat_buckets[mat_idx]
        verts = bucket["verts"]
        tris = bucket["tris"]
        if not verts or not tris:
            continue
        total_verts += len(verts)
        total_tris += len(tris)

        pos_buf = bytearray()
        nrm_buf = bytearray()
        uv_buf = bytearray()
        jnt_buf = bytearray()
        wgt_buf = bytearray()

        pmin = [1e9, 1e9, 1e9]
        pmax = [-1e9, -1e9, -1e9]

        for gp, gn, uv, bs, ws in verts:
            pos_buf.extend(struct.pack("<3f", *gp))
            nrm_buf.extend(struct.pack("<3f", *gn))
            uv_buf.extend(struct.pack("<2f", uv[0], uv[1]))
            jnt_buf.extend(struct.pack("<4B", bs[0], bs[1], bs[2], bs[3]))
            wgt_buf.extend(struct.pack("<4f", ws[0], ws[1], ws[2], ws[3]))
            for k in range(3):
                if gp[k] < pmin[k]:
                    pmin[k] = gp[k]
                if gp[k] > pmax[k]:
                    pmax[k] = gp[k]

        use_u32 = len(verts) > 65535
        idx_buf = bytearray()
        fmt_idx = "<3I" if use_u32 else "<3H"
        for a, b, c in tris:
            idx_buf.extend(struct.pack(fmt_idx, a, b, c))

        bv_pos = add_buffer_view(pos_buf, 34962)
        bv_nrm = add_buffer_view(nrm_buf, 34962)
        bv_uv = add_buffer_view(uv_buf, 34962)
        bv_jnt = add_buffer_view(jnt_buf, 34962)
        bv_wgt = add_buffer_view(wgt_buf, 34962)
        bv_idx = add_buffer_view(idx_buf, 34963)

        acc_pos = add_accessor(bv_pos, 5126, len(verts), "VEC3", pmin, pmax)
        acc_nrm = add_accessor(bv_nrm, 5126, len(verts), "VEC3")
        acc_uv = add_accessor(bv_uv, 5126, len(verts), "VEC2")
        acc_jnt = add_accessor(bv_jnt, 5121, len(verts), "VEC4")
        acc_wgt = add_accessor(bv_wgt, 5126, len(verts), "VEC4")
        acc_idx = add_accessor(bv_idx, 5125 if use_u32 else 5123, len(tris) * 3, "SCALAR")

        primitives.append({
            "attributes": {
                "POSITION": acc_pos, "NORMAL": acc_nrm, "TEXCOORD_0": acc_uv,
                "JOINTS_0": acc_jnt, "WEIGHTS_0": acc_wgt,
            },
            "indices": acc_idx,
            "material": mat_idx,
        })

    ibm_buf = bytearray()
    for m in inv_bind:
        ibm_buf.extend(struct.pack("<16f", *mat4_to_col_major(m)))
    bv_ibm = add_buffer_view(ibm_buf)
    acc_ibm = add_accessor(bv_ibm, 5126, len(bones), "MAT4")

    nodes = [{"name": "CharacterMesh", "mesh": 0, "skin": 0}]
    children_map = {i: [] for i in range(len(bones))}
    root_bones = []
    for b in bones:
        if 0 <= b["parent"] < len(bones):
            children_map[b["parent"]].append(b["index"] + 1)
        else:
            root_bones.append(b["index"] + 1)

    for i, b in enumerate(bones):
        if 0 <= b["parent"] < len(bones):
            local_m = mat4_mul(inv_bind[b["parent"]], global_bind[i])
        else:
            local_m = global_bind[i]
        t, q, _ = decompose_trs(local_m)
        node = {
            "name": b["name"],
            "translation": [round(v, 6) for v in t],
            "rotation": [round(v, 6) for v in q],
        }
        if children_map[i]:
            node["children"] = children_map[i]
        nodes.append(node)

    gltf = {
        "asset": {"version": "2.0", "generator": "Project Moga SFM->GLB Converter"},
        "scene": 0,
        "scenes": [{"nodes": [0] + root_bones}],
        "nodes": nodes,
        "skins": [{
            "name": "Skeleton",
            "inverseBindMatrices": acc_ibm,
            "joints": [i + 1 for i in range(len(bones))],
            "skeleton": root_bones[0] if root_bones else 1,
        }],
        "meshes": [{"name": "Character", "primitives": primitives}],
        "materials": materials,
        "textures": textures,
        "images": images,
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 10497}],
        "accessors": accessors,
        "bufferViews": buffer_views,
        "buffers": [{"byteLength": len(bin_data)}],
    }

    json_bytes = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    while len(json_bytes) % 4 != 0:
        json_bytes += b" "
    while len(bin_data) % 4 != 0:
        bin_data.append(0)

    total_len = 12 + 8 + len(json_bytes) + 8 + len(bin_data)
    os.makedirs(os.path.dirname(os.path.abspath(out_glb)), exist_ok=True)
    with open(out_glb, "wb") as f:
        f.write(struct.pack("<4sII", b"glTF", 2, total_len))
        f.write(struct.pack("<II", len(json_bytes), 0x4E4F534A))
        f.write(json_bytes)
        f.write(struct.pack("<II", len(bin_data), 0x004E4942))
        f.write(bin_data)

    print(f"[OK] Wrote {out_glb}: {total_verts} verts, {total_tris} tris, {len(bones)} bones, {len(primitives)} primitives ({total_len/1024/1024:.2f} MB)")


def main():
    import sys
    if len(sys.argv) == 1 or "--gui" in sys.argv[1:]:
        import sfm_to_glb_gui
        sfm_to_glb_gui.main()
        return

    ap = argparse.ArgumentParser(description="Convert Source SFM model(s) to glTF 2.0 (.glb)")
    ap.add_argument("--root", help="Root folder containing models/ and materials/ (optional with --info)")
    ap.add_argument("--mdl", action="append", required=True, help="Path to .mdl file (repeat to merge base + outfit)")
    ap.add_argument("--bodyparts", action="append", default=[], help="Per-MDL comma-separated bp=model overrides")
    ap.add_argument("--skin", type=int, default=0, help="MDL skin family index (default 0)")
    ap.add_argument("--out", help="Output .glb path (required unless --info)")
    ap.add_argument("--info", action="store_true", help="List bodyparts and skin families of the .mdl and exit")
    ap.add_argument("--height", type=float, default=1.68, help="Normalized height in meters (default 1.68)")
    ap.add_argument("--max-tex", type=int, default=2048, help="Max texture dimension in pixels (default 2048)")
    ap.add_argument("--skip-materials", default="", help="Comma-separated material names to omit")
    args = ap.parse_args()

    if args.info:
        for mdl_path in args.mdl:
            info = parse_mdl(mdl_path)
            print(f"=== {os.path.basename(mdl_path)} (v{info['version']}, {len(info['bones'])} huesos, {len(info['skin_families'])} skins) ===")
            print("Skins (--skin N):")
            for sfi, row in enumerate(info["skin_families"]):
                names = [info["textures"][idx] for idx in row if idx < len(info["textures"])]
                print(f"  --skin {sfi}: {', '.join(names[:8])}{' ...' if len(names) > 8 else ''}")
            print("Bodyparts (--bodyparts \"BP=VARIANTE,...\"):")
            for bpi, bp in enumerate(info["bodyparts"]):
                opts = [f"{mi}={m['name'] or '(vacio)'}" for mi, m in enumerate(bp["models"])]
                print(f"  BP {bpi} ({bp['name']}): " + " | ".join(opts))
        return

    if not args.root or not args.out:
        ap.error("--root and --out are required unless --info is set")

    entries = []
    for i, mdl_path in enumerate(args.mdl):
        mdl_dir = os.path.dirname(mdl_path)
        stem = os.path.splitext(os.path.basename(mdl_path))[0]
        vvd_path = find_case_insensitive(mdl_dir, stem + ".vvd")
        vtx_path = find_case_insensitive(mdl_dir, stem + ".dx90.vtx")
        if not vvd_path or not vtx_path:
            raise FileNotFoundError(f"Could not locate .vvd or .dx90.vtx next to {mdl_path}")
        mdl_info = parse_mdl(mdl_path)
        vvd_verts = parse_vvd(vvd_path)
        vtx_tris = parse_vtx_triangles(vtx_path, mdl_info)
        sel = {k: 0 for k in range(len(mdl_info["bodyparts"]))}
        bp_arg = args.bodyparts[i] if i < len(args.bodyparts) else ""
        if bp_arg:
            for pair in bp_arg.split(","):
                if "=" in pair:
                    k, v = pair.split("=", 1)
                    sel[int(k.strip())] = int(v.strip())
        entries.append({"mdl": mdl_info, "vvd": vvd_verts, "vtx": vtx_tris, "sel": sel})

    skip_mats = [s.strip() for s in args.skip_materials.split(",") if s.strip()]
    build_glb_multi(
        entries, args.root, args.out,
        skin_idx=args.skin, target_height=args.height, max_tex=args.max_tex, skip_mats=skip_mats,
    )


if __name__ == "__main__":
    main()
