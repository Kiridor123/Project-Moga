#!/usr/bin/env python3
"""
Project Moga — Conversor SFM (.rar / .zip / .7z / carpeta) -> .GLB
con Visor 3D interactivo en tiempo real (PySide6 + OpenGL).

Permite:
  - Abrir archivos .rar/.zip/.7z o carpetas con models/ y materials/
  - Detectar y fusionar 1 o varios .mdl
  - Ver en 3D (rotar 360°, zoom, pan, auto-giro) los cambios de Skin Group,
    Bodyparts y materiales omitidos ANTES de exportar
  - Elegir calidad de texturas (2048 / 1024 / 512 px) y ruta de guardado .glb
"""

import array
import ctypes
import io
import math
import os
import shutil
import subprocess
import sys
import tempfile
import threading

from PIL import Image

from PySide6.QtCore import Qt, QTimer, Signal, QObject, QPoint
from PySide6.QtGui import QImage, QMatrix4x4, QSurfaceFormat, QVector3D, QVector4D, QFont
from PySide6.QtOpenGL import (
    QOpenGLBuffer,
    QOpenGLShader,
    QOpenGLShaderProgram,
    QOpenGLTexture,
    QOpenGLVertexArrayObject,
)
from PySide6.QtOpenGLWidgets import QOpenGLWidget
from PySide6.QtWidgets import (
    QApplication,
    QCheckBox,
    QComboBox,
    QFileDialog,
    QFrame,
    QGridLayout,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QMainWindow,
    QMessageBox,
    QPushButton,
    QScrollArea,
    QSplitter,
    QTextEdit,
    QVBoxLayout,
    QWidget,
)

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import sfm_to_glb as conv

DEFAULT_SKINS_DIR = os.path.expanduser("~/.local/share/Project-Moga/mods/skins")

# =============================================================================
# Minimal OpenGL 1.1 glDrawElements binding (works on libGL.so.1 & opengl32)
# All other GL calls use Qt's portable QOpenGLFunctions (ctx.functions()).
# =============================================================================

_GL_LIB_NAME = "libGL.so.1" if sys.platform.startswith("linux") else ("opengl32" if sys.platform == "win32" else None)
_gl = ctypes.CDLL(_GL_LIB_NAME) if _GL_LIB_NAME else None

GL_COLOR_BUFFER_BIT = 0x00004000
GL_DEPTH_BUFFER_BIT = 0x00000100
GL_DEPTH_TEST = 0x0B71
GL_CULL_FACE = 0x0B44
GL_BACK = 0x0405
GL_LEQUAL = 0x0203
GL_TRIANGLES = 0x0004
GL_LINES = 0x0001
GL_UNSIGNED_INT = 0x1405
GL_TEXTURE0 = 0x84C0
GL_BLEND = 0x0BE2
GL_SRC_ALPHA = 0x0302
GL_ONE_MINUS_SRC_ALPHA = 0x0303

if _gl is not None:
    _gl.glDrawElements.argtypes = [ctypes.c_uint, ctypes.c_int, ctypes.c_uint, ctypes.c_void_p]


# =============================================================================
# Archive & Mod Discovery Helpers
# =============================================================================

def find_mod_roots_and_mdls(base_dir):
    found = []
    for dirpath, _, filenames in os.walk(base_dir):
        for fn in sorted(filenames):
            if fn.lower().endswith(".mdl"):
                mdl_path = os.path.join(dirpath, fn)
                root_dir = base_dir
                cur = dirpath
                for _ in range(10):
                    if os.path.basename(cur).lower() == "models":
                        root_dir = os.path.dirname(cur)
                        break
                    parent = os.path.dirname(cur)
                    if parent == cur:
                        break
                    cur = parent
                found.append((mdl_path, root_dir))
    found.sort(key=lambda item: item[0].lower())
    return found


def extract_archive(archive_path, dst_dir):
    ext = os.path.splitext(archive_path)[1].lower()
    if ext == ".zip":
        import zipfile
        with zipfile.ZipFile(archive_path, "r") as zf:
            zf.extractall(dst_dir)
        return
    candidates = []
    if ext == ".rar":
        candidates.append(["unrar", "x", "-o+", "-y", archive_path, dst_dir + "/"])
    candidates.extend([
        ["7z", "x", "-y", f"-o{dst_dir}", archive_path],
        ["unar", "-f", "-o", dst_dir, archive_path],
        ["bsdtar", "-xf", archive_path, "-C", dst_dir],
    ])
    last_err = ""
    for cmd in candidates:
        if shutil.which(cmd[0]) is None:
            continue
        res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if res.returncode == 0:
            return
        last_err = (res.stderr or res.stdout or "").strip()
    raise RuntimeError(f"No se pudo descomprimir '{os.path.basename(archive_path)}'.\n{last_err}")


# =============================================================================
# Preview Mesh & Texture Cache Builder (fast, runs off UI thread)
# =============================================================================

class PreviewMeshData:
    """CPU-side preview geometry ready for instant VBO/EBO upload."""
    def __init__(self, mat_name, verts_bytes, indices_bytes, index_count, vtf_path, base_color, alpha_cutoff, double_sided, eye_mode=None):
        self.mat_name = mat_name
        self.verts_bytes = verts_bytes
        self.indices_bytes = indices_bytes
        self.index_count = index_count
        self.vtf_path = vtf_path
        self.base_color = base_color
        self.alpha_cutoff = alpha_cutoff
        self.double_sided = double_sided
        self.eye_mode = eye_mode


def build_preview_meshes(entries, root_dir, skin_idx=0, skip_mats=(), target_height=1.68):
    skip_low = {s.lower() for s in skip_mats}

    # Compute global Z bounds across selected bodyparts
    min_z, max_z = 1e9, -1e9
    for e in entries:
        mdl = e["mdl"]
        vvd = e["vvd"]
        sel = e["sel"]
        for bpi, bp in enumerate(mdl["bodyparts"]):
            sm = sel.get(bpi, 0)
            if sm < 0 or sm >= len(bp["models"]):
                continue
            model = bp["models"][sm]
            for mesh in model["meshes"]:
                base_v = model["vertex_base"] + mesh["vert_offset"]
                for k in range(0, mesh["num_verts"], max(1, mesh["num_verts"] // 250)):
                    z = vvd[base_v + k][0][2]
                    if z < min_z:
                        min_z = z
                    if z > max_z:
                        max_z = z
    if max_z <= min_z:
        min_z, max_z = 0.0, 70.0
    scale = target_height / max(1e-3, max_z - min_z)

    vmt_cache = {}
    buckets = {}

    for ei, e in enumerate(entries):
        mdl = e["mdl"]
        vvd = e["vvd"]
        vtx = e["vtx"]
        sel = e["sel"]
        materials_dir = os.path.join(e.get("root", root_dir), "materials")
        sf = mdl["skin_families"][min(skin_idx, len(mdl["skin_families"]) - 1)]

        for bpi, bp in enumerate(mdl["bodyparts"]):
            sm = sel.get(bpi, 0)
            if sm < 0 or sm >= len(bp["models"]):
                continue
            model = bp["models"][sm]
            if not model["meshes"]:
                continue
            vtx_meshes = vtx[bpi][sm]
            for msi, mesh in enumerate(model["meshes"]):
                if msi >= len(vtx_meshes) or not vtx_meshes[msi]:
                    continue
                raw_mat = mesh["material"]
                tex_i = sf[raw_mat] if raw_mat < len(sf) else raw_mat
                mat_name = mdl["textures"][tex_i]
                key = mat_name.lower()
                if key in skip_low:
                    continue

                if key not in vmt_cache:
                    vmt_info = {
                        "shader": "", "basetexture": None, "iris": None, "is_eye": False, "eye_mode": None,
                        "translucent": False, "alphatest": False,
                        "alphatestreference": 0.45, "nocull": False, "color2": [1.0, 1.0, 1.0],
                    }
                    for td in mdl["texdirs"]:
                        vp = conv.find_case_insensitive(materials_dir, f"{td}/{mat_name}.vmt")
                        if vp:
                            vmt_info = conv.parse_vmt(vp)
                            break
                    vtf_path = None
                    if vmt_info["basetexture"]:
                        vtf_path = conv.find_case_insensitive(materials_dir, vmt_info["basetexture"] + ".vtf")
                    vmt_cache[key] = (mat_name, vmt_info, vtf_path)
                else:
                    _, vmt_info, _ = vmt_cache[key]

                if key not in buckets:
                    buckets[key] = {"vfloats": array.array("f"), "vmap": {}, "idxs": array.array("I")}
                bucket = buckets[key]
                vfloats = bucket["vfloats"]
                vmap = bucket["vmap"]
                idxs = bucket["idxs"]
                base_v = model["vertex_base"] + mesh["vert_offset"]
                eyeball = conv.resolve_mesh_eyeball(model, mesh, vvd) if vmt_info["is_eye"] else None
                eye_mode = vmt_info["eye_mode"]

                def get_v(local_id):
                    gid = base_v + local_id
                    vk = (ei, bpi, msi, gid) if eyeball is not None else (ei, gid)
                    res = vmap.get(vk)
                    if res is not None:
                        return res
                    pos, nrm, uv, _, _ = vvd[gid]
                    if eyeball is not None:
                        uv = conv.project_eye_uv(pos, eyeball, eye_mode)
                    px, py, pz = pos[0] * scale, (pos[2] - min_z) * scale, -pos[1] * scale
                    nx, ny, nz = nrm[0], nrm[2], -nrm[1]
                    nl = math.sqrt(nx * nx + ny * ny + nz * nz)
                    if nl > 1e-7:
                        nx, ny, nz = nx / nl, ny / nl, nz / nl
                    else:
                        nx, ny, nz = 0.0, 1.0, 0.0
                    idx = len(vfloats) // 8
                    vfloats.extend((px, py, pz, nx, ny, nz, uv[0], uv[1]))
                    vmap[vk] = idx
                    return idx

                tris = vtx_meshes[msi]
                pos_votes = 0
                neg_votes = 0
                mapped = []
                for a, b, c in tris:
                    ia = get_v(a)
                    ib = get_v(b)
                    ic = get_v(c)
                    mapped.append((ia, ib, ic))
                    if len(mapped) <= 150:
                        o0, o1, o2 = ia * 8, ib * 8, ic * 8
                        e1x, e1y, e1z = vfloats[o1] - vfloats[o0], vfloats[o1 + 1] - vfloats[o0 + 1], vfloats[o1 + 2] - vfloats[o0 + 2]
                        e2x, e2y, e2z = vfloats[o2] - vfloats[o0], vfloats[o2 + 1] - vfloats[o0 + 1], vfloats[o2 + 2] - vfloats[o0 + 2]
                        cx = e1y * e2z - e1z * e2y
                        cy = e1z * e2x - e1x * e2z
                        cz = e1x * e2y - e1y * e2x
                        if cx * vfloats[o0 + 3] + cy * vfloats[o0 + 4] + cz * vfloats[o0 + 5] >= 0.0:
                            pos_votes += 1
                        else:
                            neg_votes += 1

                flip = neg_votes > pos_votes
                if flip:
                    for ia, ib, ic in mapped:
                        idxs.extend((ia, ic, ib))
                else:
                    for ia, ib, ic in mapped:
                        idxs.extend((ia, ib, ic))

    out = []
    # Opaque first, alpha-cutout second
    ordered_keys = sorted(
        buckets.keys(),
        key=lambda k: (1 if (vmt_cache[k][1]["translucent"] or vmt_cache[k][1]["alphatest"]) else 0, k),
    )
    for k in ordered_keys:
        b = buckets[k]
        if not b["idxs"]:
            continue
        mat_name, vmt_info, vtf_path = vmt_cache[k]
        alpha_cut = float(vmt_info["alphatestreference"]) if (vmt_info["translucent"] or vmt_info["alphatest"]) else 0.0
        ds = bool(
            vmt_info["nocull"] or vmt_info["translucent"] or vmt_info["alphatest"]
            or any(tok in k for tok in ("suit", "clothes", "hair", "feather", "skirt", "visor"))
        )
        c2 = vmt_info["color2"]
        out.append(PreviewMeshData(
            mat_name=mat_name,
            verts_bytes=b["vfloats"].tobytes(),
            indices_bytes=b["idxs"].tobytes(),
            index_count=len(b["idxs"]),
            vtf_path=vtf_path,
            base_color=(c2[0], c2[1], c2[2], 1.0),
            alpha_cutoff=alpha_cut,
            double_sided=ds,
            eye_mode=vmt_info["eye_mode"],
        ))
    return out


# =============================================================================
# Hardware-Accelerated 3D Preview Widget (QOpenGLWidget)
# =============================================================================

_VERT_SRC = """#version 330 core
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_nrm;
layout(location = 2) in vec2 a_uv;

uniform mat4 u_mvp;
uniform mat4 u_model;

out vec3 v_worldPos;
out vec3 v_normal;
out vec2 v_uv;

void main() {
    vec4 wp = u_model * vec4(a_pos, 1.0);
    v_worldPos = wp.xyz;
    v_normal = mat3(u_model) * a_nrm;
    v_uv = a_uv;
    gl_Position = u_mvp * vec4(a_pos, 1.0);
}
"""

_FRAG_SRC = """#version 330 core
uniform sampler2D u_tex;
uniform vec4 u_baseColor;
uniform float u_alphaCutoff;
uniform vec3 u_camPos;
uniform int u_isGrid;

in vec3 v_worldPos;
in vec3 v_normal;
in vec2 v_uv;

out vec4 o_color;

void main() {
    if (u_isGrid != 0) {
        float dist = length(v_worldPos.xz);
        float fade = clamp(1.0 - dist / 2.2, 0.0, 1.0);
        o_color = vec4(0.18, 0.45, 0.56, 0.42 * fade);
        return;
    }

    vec4 tex = texture(u_tex, v_uv) * u_baseColor;
    if (u_alphaCutoff > 0.0 && tex.a < u_alphaCutoff) {
        discard;
    }

    vec3 N = normalize(v_normal);
    if (!gl_FrontFacing) N = -N;
    vec3 V = normalize(u_camPos - v_worldPos);
    vec3 L = normalize(vec3(0.45, 0.78, 0.55));
    vec3 L2 = normalize(vec3(-0.6, 0.3, -0.5));

    float NdotL = dot(N, L);
    float wrapDiff = clamp(NdotL * 0.55 + 0.45, 0.0, 1.0);
    float directDiff = max(NdotL, 0.0);
    float diff = mix(wrapDiff, directDiff, 0.40);
    float fill = max(dot(N, L2), 0.0) * 0.22;

    vec3 H = normalize(L + V);
    float spec = pow(max(dot(N, H), 0.0), 28.0) * 0.18;
    float rim = pow(1.0 - max(dot(N, V), 0.0), 3.0) * 0.16;

    vec3 ambient = vec3(0.38, 0.41, 0.46);
    vec3 keyCol = vec3(0.95, 0.93, 0.90);
    vec3 fillCol = vec3(0.55, 0.72, 0.85);
    vec3 lit = tex.rgb * (ambient + keyCol * diff + fillCol * fill) + keyCol * (spec + rim);
    o_color = vec4(lit, 1.0);
}
"""


class GpuPreviewMesh:
    def __init__(self):
        self.vao = None
        self.vbo = None
        self.ebo = None
        self.index_count = 0
        self.vtf_path = None
        self.base_color = (1.0, 1.0, 1.0, 1.0)
        self.alpha_cutoff = 0.0
        self.double_sided = True

    def destroy(self):
        if self.vbo:
            self.vbo.destroy()
        if self.ebo:
            self.ebo.destroy()
        if self.vao:
            self.vao.destroy()


class Preview3DWidget(QOpenGLWidget):
    def __init__(self, parent=None):
        super().__init__(parent)
        self.setMinimumSize(360, 420)
        self.program = None
        self.white_tex = None
        self.grid_vao = None
        self.grid_vbo = None
        self.grid_vert_count = 0

        self.gpu_meshes = []
        self.pending_meshes = None
        self.pending_images = {}  # vtf_path -> QImage
        self.gl_textures = {}     # vtf_path -> QOpenGLTexture

        # Orbit camera state (looking at character center ~0.92m high)
        self.yaw = 0.0
        self.pitch = 8.0
        self.distance = 2.65
        self.target_y = 0.90
        self.target_x = 0.0
        self.last_mouse = QPoint()
        self.drag_mode = None
        self.auto_rotate = False

        self.spin_timer = QTimer(self)
        self.spin_timer.timeout.connect(self._tick_spin)
        self.spin_timer.start(16)

    def set_preview_meshes(self, mesh_list):
        self.pending_meshes = mesh_list
        self.update()

    def supply_texture_image(self, vtf_path, qimage):
        self.pending_images[vtf_path] = qimage
        self.update()

    def set_camera_preset(self, yaw, pitch, dist, ty):
        self.yaw = yaw
        self.pitch = pitch
        self.distance = dist
        self.target_x = 0.0
        self.target_y = ty
        self.update()

    def set_auto_rotate(self, enabled):
        self.auto_rotate = bool(enabled)

    def _tick_spin(self):
        if self.auto_rotate and self.drag_mode is None:
            self.yaw = (self.yaw + 0.65) % 360.0
            self.update()

    def initializeGL(self):
        ctx = self.context()
        if ctx is not None:
            ctx.aboutToBeDestroyed.connect(self._cleanup_gl)
        self.program = QOpenGLShaderProgram(self)
        if not self.program.addShaderFromSourceCode(QOpenGLShader.Vertex, _VERT_SRC):
            print("[Visor 3D] Vertex shader error:", self.program.log(), file=sys.stderr)
        if not self.program.addShaderFromSourceCode(QOpenGLShader.Fragment, _FRAG_SRC):
            print("[Visor 3D] Fragment shader error:", self.program.log(), file=sys.stderr)
        if not self.program.link():
            print("[Visor 3D] Link error:", self.program.log(), file=sys.stderr)

        # Cache integer uniform locations (PySide6 setUniformValue(str, int/float) has broken overloads)
        self.loc_mvp = self.program.uniformLocation("u_mvp")
        self.loc_model = self.program.uniformLocation("u_model")
        self.loc_camPos = self.program.uniformLocation("u_camPos")
        self.loc_tex = self.program.uniformLocation("u_tex")
        self.loc_isGrid = self.program.uniformLocation("u_isGrid")
        self.loc_baseColor = self.program.uniformLocation("u_baseColor")
        self.loc_alphaCutoff = self.program.uniformLocation("u_alphaCutoff")

        # 1x1 white fallback texture
        wimg = QImage(1, 1, QImage.Format_RGBA8888)
        wimg.fill(Qt.white)
        self.white_tex = QOpenGLTexture(wimg, QOpenGLTexture.DontGenerateMipMaps)
        self.white_tex.setMinMagFilters(QOpenGLTexture.Linear, QOpenGLTexture.Linear)

        # Build subtle studio floor grid at Y=0
        grid_floats = array.array("f")
        span = 2.0
        step = 0.25
        n = int(span / step)
        for i in range(-n, n + 1):
            c = i * step
            grid_floats.extend((c, 0.0, -span, 0.0, 1.0, 0.0, 0.0, 0.0))
            grid_floats.extend((c, 0.0,  span, 0.0, 1.0, 0.0, 0.0, 0.0))
            grid_floats.extend((-span, 0.0, c, 0.0, 1.0, 0.0, 0.0, 0.0))
            grid_floats.extend(( span, 0.0, c, 0.0, 1.0, 0.0, 0.0, 0.0))
        self.grid_vert_count = len(grid_floats) // 8
        self.grid_vao = QOpenGLVertexArrayObject(self)
        self.grid_vao.create()
        self.grid_vao.bind()
        self.grid_vbo = QOpenGLBuffer(QOpenGLBuffer.VertexBuffer)
        self.grid_vbo.create()
        self.grid_vbo.bind()
        gb = grid_floats.tobytes()
        self.grid_vbo.allocate(gb, len(gb))
        self.program.bind()
        self.program.enableAttributeArray(0)
        self.program.setAttributeBuffer(0, 0x1406, 0, 3, 32)
        self.program.enableAttributeArray(1)
        self.program.setAttributeBuffer(1, 0x1406, 12, 3, 32)
        self.program.enableAttributeArray(2)
        self.program.setAttributeBuffer(2, 0x1406, 24, 2, 32)
        self.program.release()
        self.grid_vao.release()

    def _cleanup_gl(self):
        self.makeCurrent()
        for gm in self.gpu_meshes:
            gm.destroy()
        self.gpu_meshes.clear()
        for tex in self.gl_textures.values():
            tex.destroy()
        self.gl_textures.clear()
        if self.white_tex is not None:
            self.white_tex.destroy()
            self.white_tex = None
        if self.grid_vbo is not None:
            self.grid_vbo.destroy()
            self.grid_vbo = None
        if self.grid_vao is not None:
            self.grid_vao.destroy()
            self.grid_vao = None
        self.doneCurrent()

    def _upload_pending(self):
        # Upload any newly decoded textures
        if self.pending_images:
            for vtf_path, qimg in list(self.pending_images.items()):
                if vtf_path in self.gl_textures:
                    self.gl_textures[vtf_path].destroy()
                tex = QOpenGLTexture(qimg, QOpenGLTexture.GenerateMipMaps)
                tex.setMinMagFilters(QOpenGLTexture.LinearMipMapLinear, QOpenGLTexture.Linear)
                tex.setWrapMode(QOpenGLTexture.Repeat)
                self.gl_textures[vtf_path] = tex
            self.pending_images.clear()

        # Upload newly built mesh list
        if self.pending_meshes is not None:
            for gm in self.gpu_meshes:
                gm.destroy()
            self.gpu_meshes.clear()

            for pm in self.pending_meshes:
                gm = GpuPreviewMesh()
                gm.index_count = pm.index_count
                gm.vtf_path = pm.vtf_path
                gm.base_color = pm.base_color
                gm.alpha_cutoff = pm.alpha_cutoff
                gm.double_sided = pm.double_sided

                gm.vao = QOpenGLVertexArrayObject(self)
                gm.vao.create()
                gm.vao.bind()

                gm.vbo = QOpenGLBuffer(QOpenGLBuffer.VertexBuffer)
                gm.vbo.create()
                gm.vbo.bind()
                gm.vbo.allocate(pm.verts_bytes, len(pm.verts_bytes))

                gm.ebo = QOpenGLBuffer(QOpenGLBuffer.IndexBuffer)
                gm.ebo.create()
                gm.ebo.bind()
                gm.ebo.allocate(pm.indices_bytes, len(pm.indices_bytes))

                self.program.bind()
                self.program.enableAttributeArray(0)
                self.program.setAttributeBuffer(0, 0x1406, 0, 3, 32)
                self.program.enableAttributeArray(1)
                self.program.setAttributeBuffer(1, 0x1406, 12, 3, 32)
                self.program.enableAttributeArray(2)
                self.program.setAttributeBuffer(2, 0x1406, 24, 2, 32)
                self.program.release()

                gm.vao.release()
                self.gpu_meshes.append(gm)
            self.pending_meshes = None

    def paintGL(self):
        ctx = self.context()
        if _gl is None or self.program is None or ctx is None:
            return
        gl = ctx.functions()
        self._upload_pending()

        gl.glClearColor(0.045, 0.095, 0.135, 1.0)
        gl.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT)
        gl.glEnable(GL_DEPTH_TEST)
        gl.glDepthFunc(GL_LEQUAL)

        w = max(1, self.width())
        h = max(1, self.height())
        proj = QMatrix4x4()
        proj.perspective(38.0, float(w) / float(h), 0.05, 50.0)

        yr = math.radians(self.yaw)
        pr = math.radians(self.pitch)
        cx = self.target_x + self.distance * math.cos(pr) * math.sin(yr)
        cy = self.target_y + self.distance * math.sin(pr)
        cz = self.distance * math.cos(pr) * math.cos(yr)
        cam_pos = QVector3D(cx, cy, cz)
        target = QVector3D(self.target_x, self.target_y, 0.0)

        view = QMatrix4x4()
        view.lookAt(cam_pos, target, QVector3D(0.0, 1.0, 0.0))
        model = QMatrix4x4()
        mvp = proj * view * model

        self.program.bind()
        self.program.setUniformValue(self.loc_mvp, mvp)
        self.program.setUniformValue(self.loc_model, model)
        self.program.setUniformValue(self.loc_camPos, cam_pos)
        gl.glUniform1i(self.loc_tex, 0)

        # Draw studio grid
        gl.glEnable(GL_BLEND)
        gl.glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA)
        gl.glDisable(GL_CULL_FACE)
        gl.glUniform1i(self.loc_isGrid, 1)
        self.grid_vao.bind()
        gl.glDrawArrays(GL_LINES, 0, self.grid_vert_count)
        self.grid_vao.release()
        gl.glDisable(GL_BLEND)

        # Draw character meshes
        gl.glUniform1i(self.loc_isGrid, 0)
        gl.glActiveTexture(GL_TEXTURE0)
        gl.glCullFace(GL_BACK)

        for gm in self.gpu_meshes:
            if gm.double_sided:
                gl.glDisable(GL_CULL_FACE)
            else:
                gl.glEnable(GL_CULL_FACE)

            tex = self.gl_textures.get(gm.vtf_path, self.white_tex)
            tex.bind(0)
            r, g, b, a = gm.base_color
            self.program.setUniformValue(self.loc_baseColor, QVector4D(r, g, b, a))
            gl.glUniform1f(self.loc_alphaCutoff, float(gm.alpha_cutoff))

            gm.vao.bind()
            _gl.glDrawElements(GL_TRIANGLES, gm.index_count, GL_UNSIGNED_INT, ctypes.c_void_p(0))
            gm.vao.release()

        self.program.release()

    def mousePressEvent(self, event):
        self.last_mouse = event.position().toPoint()
        if event.button() == Qt.LeftButton:
            self.drag_mode = "orbit"
        elif event.button() in (Qt.RightButton, Qt.MiddleButton):
            self.drag_mode = "pan"

    def mouseReleaseEvent(self, event):
        self.drag_mode = None

    def mouseMoveEvent(self, event):
        pos = event.position().toPoint()
        dx = pos.x() - self.last_mouse.x()
        dy = pos.y() - self.last_mouse.y()
        self.last_mouse = pos
        if self.drag_mode == "orbit":
            self.yaw = (self.yaw - dx * 0.55) % 360.0
            self.pitch = max(-75.0, min(75.0, self.pitch + dy * 0.45))
            self.update()
        elif self.drag_mode == "pan":
            self.target_y = max(0.05, min(1.85, self.target_y + dy * 0.003 * self.distance))
            self.target_x = max(-0.8, min(0.8, self.target_x - dx * 0.002 * self.distance))
            self.update()

    def wheelEvent(self, event):
        delta = event.angleDelta().y()
        factor = 0.88 if delta > 0 else 1.14
        self.distance = max(0.45, min(6.5, self.distance * factor))
        self.update()


# =============================================================================
# Cross-thread Signals & Main Application Window
# =============================================================================

class WorkerSignals(QObject):
    log = Signal(str)
    archive_ready = Signal(str, str)
    archive_error = Signal(str)
    preview_ready = Signal(object, int)
    tex_ready = Signal(str, object)
    convert_done = Signal(str, float)
    convert_error = Signal(str)


class SfmToGlbWindow(QMainWindow):
    def __init__(self):
        super().__init__()
        self.setWindowTitle("Project Moga — Conversor de Skins SFM a .GLB (con Visor 3D)")
        self.resize(1320, 800)
        self.setMinimumSize(1020, 640)

        self.signals = WorkerSignals()
        self.signals.log.connect(self._append_log)
        self.signals.archive_ready.connect(self._load_directory)
        self.signals.archive_error.connect(lambda err: QMessageBox.critical(self, "Error al descomprimir", err))
        self.signals.preview_ready.connect(self._on_preview_ready)
        self.signals.tex_ready.connect(self._on_tex_ready)
        self.signals.convert_done.connect(self._on_convert_done)
        self.signals.convert_error.connect(self._on_convert_error)

        self.temp_dirs = []
        self.mdl_items = []
        self.tex_decoded = set()
        self.tex_lock = threading.Lock()
        self.preview_gen = 0
        self.converting = False

        self._apply_dark_theme()
        self._build_ui()

    def _apply_dark_theme(self):
        self.setStyleSheet("""
            QMainWindow, QWidget { background-color: #0a161f; color: #e8f4f8; font-size: 13px; }
            QFrame#Panel { background-color: #10222f; border: 1px solid #1c3b50; border-radius: 8px; }
            QFrame#Card { background-color: #162d3d; border: 1px solid #244b63; border-radius: 6px; }
            QLabel#Title { color: #f4ca4c; font-size: 17px; font-weight: bold; }
            QLabel#Section { color: #2ec4d6; font-size: 13px; font-weight: bold; }
            QLabel#Muted { color: #8fb3c4; font-size: 11px; }
            QPushButton { background-color: #1b3b50; color: #e8f4f8; border: 1px solid #295672; border-radius: 5px; padding: 6px 12px; }
            QPushButton:hover { background-color: #24506b; }
            QPushButton:disabled { background-color: #132530; color: #647c8a; }
            QPushButton#Accent { background-color: #1b8ea0; border: 1px solid #35c5db; color: #ffffff; font-weight: bold; font-size: 14px; padding: 8px 18px; }
            QPushButton#Accent:hover { background-color: #25acc2; }
            QPushButton#CamBtn { padding: 4px 10px; font-size: 12px; }
            QComboBox, QLineEdit { background-color: #162d3d; color: #e8f4f8; border: 1px solid #2a536c; border-radius: 4px; padding: 4px 8px; }
            QComboBox QAbstractItemView { background-color: #10222f; color: #e8f4f8; selection-background-color: #1d6c7c; }
            QScrollArea { border: none; background: transparent; }
            QTextEdit { background-color: #071017; color: #b8dde8; border: 1px solid #193242; border-radius: 5px; font-family: monospace; font-size: 11px; }
            QCheckBox { spacing: 6px; }
        """)

    def _build_ui(self):
        central = QWidget()
        self.setCentralWidget(central)
        root_lay = QVBoxLayout(central)
        root_lay.setContentsMargins(12, 10, 12, 10)
        root_lay.setSpacing(8)

        # Header
        hdr = QHBoxLayout()
        t = QLabel("Project Moga — Conversor SFM → .GLB con Visor 3D")
        t.setObjectName("Title")
        hdr.addWidget(t)
        hdr.addStretch()
        sub = QLabel("Arrastra con clic izq. para rotar • Rueda = zoom • Clic der. = mover cámara")
        sub.setObjectName("Muted")
        hdr.addWidget(sub)
        root_lay.addLayout(hdr)

        # Source Bar
        src_frame = QFrame()
        src_frame.setObjectName("Panel")
        src_lay = QHBoxLayout(src_frame)
        src_lay.setContentsMargins(10, 8, 10, 8)
        s_lbl = QLabel("1. Origen:")
        s_lbl.setObjectName("Section")
        src_lay.addWidget(s_lbl)
        btn_arch = QPushButton("Abrir .rar / .zip / .7z...")
        btn_arch.clicked.connect(self._open_archive)
        src_lay.addWidget(btn_arch)
        btn_dir = QPushButton("Abrir carpeta (models + materials)...")
        btn_dir.clicked.connect(self._open_folder)
        src_lay.addWidget(btn_dir)
        self.src_label = QLabel("Ningún mod cargado todavía")
        self.src_label.setObjectName("Muted")
        src_lay.addWidget(self.src_label, 1)
        root_lay.addWidget(src_frame)

        # 3-Column Splitter: Models | 3D Preview | Bodyparts & Skin
        splitter = QSplitter(Qt.Horizontal)
        root_lay.addWidget(splitter, 1)

        # --- LEFT: Models list ---
        left_frame = QFrame()
        left_frame.setObjectName("Panel")
        left_lay = QVBoxLayout(left_frame)
        left_lay.setContentsMargins(10, 10, 10, 10)
        l_sec = QLabel("2. Modelos .mdl detectados")
        l_sec.setObjectName("Section")
        left_lay.addWidget(l_sec)
        l_hint = QLabel("Marca 1 o varios para fusionarlos.")
        l_hint.setObjectName("Muted")
        left_lay.addWidget(l_hint)

        self.models_area = QScrollArea()
        self.models_area.setWidgetResizable(True)
        self.models_container = QWidget()
        self.models_container.setStyleSheet("background: transparent;")
        self.models_vbox = QVBoxLayout(self.models_container)
        self.models_vbox.setContentsMargins(0, 0, 4, 0)
        self.models_vbox.setSpacing(6)
        self.models_vbox.addStretch()
        self.models_area.setWidget(self.models_container)
        left_lay.addWidget(self.models_area, 1)
        splitter.addWidget(left_frame)

        # --- CENTER: Live 3D Viewport ---
        mid_frame = QFrame()
        mid_frame.setObjectName("Panel")
        mid_lay = QVBoxLayout(mid_frame)
        mid_lay.setContentsMargins(8, 8, 8, 8)
        mid_lay.setSpacing(6)

        pv_hdr = QHBoxLayout()
        pv_title = QLabel("Vista previa 3D en vivo")
        pv_title.setObjectName("Section")
        pv_hdr.addWidget(pv_title)
        pv_hdr.addStretch()
        self.pv_status = QLabel("Sin modelo")
        self.pv_status.setObjectName("Muted")
        pv_hdr.addWidget(self.pv_status)
        mid_lay.addLayout(pv_hdr)

        self.viewer = Preview3DWidget()
        mid_lay.addWidget(self.viewer, 1)

        cam_row = QHBoxLayout()
        for label, args in (
            ("Frente", (0.0, 8.0, 2.55, 0.90)),
            ("Espalda", (180.0, 8.0, 2.55, 0.90)),
            ("Cara", (0.0, 4.0, 0.85, 1.50)),
            ("Cadera", (12.0, 6.0, 1.25, 0.88)),
        ):
            b = QPushButton(label)
            b.setObjectName("CamBtn")
            b.clicked.connect(lambda _, a=args: self.viewer.set_camera_preset(*a))
            cam_row.addWidget(b)
        self.spin_chk = QCheckBox("Auto-girar")
        self.spin_chk.toggled.connect(self.viewer.set_auto_rotate)
        cam_row.addStretch()
        cam_row.addWidget(self.spin_chk)
        mid_lay.addLayout(cam_row)
        splitter.addWidget(mid_frame)

        # --- RIGHT: Skins & Bodyparts ---
        right_frame = QFrame()
        right_frame.setObjectName("Panel")
        right_lay = QVBoxLayout(right_frame)
        right_lay.setContentsMargins(10, 10, 10, 10)
        r_sec = QLabel("3. Skin y Partes (Bodyparts)")
        r_sec.setObjectName("Section")
        right_lay.addWidget(r_sec)

        opts_grid = QGridLayout()
        opts_grid.setSpacing(6)
        opts_grid.addWidget(QLabel("Skin Group:"), 0, 0)
        self.skin_combo = QComboBox()
        self.skin_combo.addItem("0 (Predeterminada)")
        self.skin_combo.currentIndexChanged.connect(self._schedule_preview_update)
        opts_grid.addWidget(self.skin_combo, 0, 1)

        opts_grid.addWidget(QLabel("Texturas máx.:"), 1, 0)
        self.tex_combo = QComboBox()
        self.tex_combo.addItems(["2048 px (HD PC)", "1024 px (PC / Android)", "512 px (Ultra Ligero)"])
        opts_grid.addWidget(self.tex_combo, 1, 1)

        opts_grid.addWidget(QLabel("Omitir materiales:"), 2, 0)
        self.skip_edit = QLineEdit("genitals_interior")
        self.skip_edit.editingFinished.connect(self._schedule_preview_update)
        opts_grid.addWidget(self.skip_edit, 2, 1)
        opts_grid.setColumnStretch(1, 1)
        right_lay.addLayout(opts_grid)

        self.bp_area = QScrollArea()
        self.bp_area.setWidgetResizable(True)
        self.bp_container = QWidget()
        self.bp_container.setStyleSheet("background: transparent;")
        self.bp_vbox = QVBoxLayout(self.bp_container)
        self.bp_vbox.setContentsMargins(0, 4, 4, 0)
        self.bp_vbox.setSpacing(6)
        self.bp_vbox.addStretch()
        self.bp_area.setWidget(self.bp_container)
        right_lay.addWidget(self.bp_area, 1)
        splitter.addWidget(right_frame)

        splitter.setSizes([260, 560, 460])

        # Output bar
        out_frame = QFrame()
        out_frame.setObjectName("Panel")
        out_lay = QHBoxLayout(out_frame)
        out_lay.setContentsMargins(10, 8, 10, 8)
        o_sec = QLabel("4. Guardar .glb en:")
        o_sec.setObjectName("Section")
        out_lay.addWidget(o_sec)
        os.makedirs(DEFAULT_SKINS_DIR, exist_ok=True)
        self.out_edit = QLineEdit(os.path.join(DEFAULT_SKINS_DIR, "MiSkin.glb"))
        out_lay.addWidget(self.out_edit, 1)
        btn_out = QPushButton("Elegir destino...")
        btn_out.clicked.connect(self._choose_output)
        out_lay.addWidget(btn_out)
        self.convert_btn = QPushButton("Convertir a .GLB")
        self.convert_btn.setObjectName("Accent")
        self.convert_btn.clicked.connect(self._start_convert)
        out_lay.addWidget(self.convert_btn)
        root_lay.addWidget(out_frame)

        # Log console
        self.log_box = QTextEdit()
        self.log_box.setReadOnly(True)
        self.log_box.setMaximumHeight(95)
        root_lay.addWidget(self.log_box)
        self._append_log("Listo. Abre un archivo .rar/.zip/.7z o una carpeta con models/ y materials/ para previsualizar en 3D.")

    def _append_log(self, text):
        self.log_box.append(text.rstrip())

    def _open_archive(self):
        start_dir = os.path.expanduser("~/Descargas") if os.path.isdir(os.path.expanduser("~/Descargas")) else os.path.expanduser("~")
        path, _ = QFileDialog.getOpenFileName(
            self, "Seleccionar archivo comprimido SFM", start_dir,
            "Archivos comprimidos (*.rar *.zip *.7z *.RAR *.ZIP *.7Z);;Todos (*.*)"
        )
        if not path:
            return
        self.src_label.setText(f"Extrayendo {os.path.basename(path)}...")
        self._append_log(f"Descomprimiendo {os.path.basename(path)}...")

        def worker():
            tmp = tempfile.mkdtemp(prefix="moga_sfm_")
            self.temp_dirs.append(tmp)
            try:
                extract_archive(path, tmp)
                self.signals.archive_ready.emit(tmp, os.path.basename(path))
            except Exception as ex:
                self.signals.log.emit(f"[ERROR] {ex}")
                self.signals.archive_error.emit(str(ex))

        threading.Thread(target=worker, daemon=True).start()

    def _open_folder(self):
        start_dir = os.path.expanduser("~/Descargas") if os.path.isdir(os.path.expanduser("~/Descargas")) else os.path.expanduser("~")
        folder = QFileDialog.getExistingDirectory(self, "Seleccionar carpeta del mod (models + materials)", start_dir)
        if folder:
            self._load_directory(folder, folder)

    def _clear_layout(self, layout):
        while layout.count():
            item = layout.takeAt(0)
            w = item.widget()
            if w is not None:
                w.deleteLater()

    def _load_directory(self, base_dir, display_name):
        pairs = find_mod_roots_and_mdls(base_dir)
        self.mdl_items.clear()
        self._clear_layout(self.models_vbox)

        if not pairs:
            self.src_label.setText(f"Sin .mdl en: {display_name}")
            self.models_vbox.addStretch()
            QMessageBox.warning(self, "Sin modelos .mdl", "No se encontró ningún archivo .mdl en esa ubicación.")
            return

        self.src_label.setText(f"{display_name} ({len(pairs)} .mdl)")
        self._append_log(f"Cargando {len(pairs)} modelo(s) desde {display_name}...")

        for mdl_path, root_dir in pairs:
            stem = os.path.splitext(os.path.basename(mdl_path))[0]
            mdl_dir = os.path.dirname(mdl_path)
            vvd_path = conv.find_case_insensitive(mdl_dir, stem + ".vvd")
            vtx_path = conv.find_case_insensitive(mdl_dir, stem + ".dx90.vtx")
            if not (vvd_path and vtx_path):
                self._append_log(f"  [INCOMPLETO] {os.path.basename(mdl_path)} (falta .vvd o .dx90.vtx)")
                continue
            try:
                info = conv.parse_mdl(mdl_path)
                vvd = conv.parse_vvd(vvd_path)
                vtx = conv.parse_vtx_triangles(vtx_path, info)
            except Exception as ex:
                self._append_log(f"  [OMITIDO] {os.path.basename(mdl_path)}: {ex}")
                continue

            card = QFrame()
            card.setObjectName("Card")
            cl = QVBoxLayout(card)
            cl.setContentsMargins(8, 6, 8, 6)
            cl.setSpacing(2)

            chk = QCheckBox(os.path.basename(mdl_path))
            chk.setChecked(len(self.mdl_items) == 0)
            chk.toggled.connect(self._rebuild_right_panel)
            cl.addWidget(chk)

            meta = QLabel(f"{len(info['bones'])} huesos • {len(info['skin_families'])} skin(s) • {len(info['bodyparts'])} partes")
            meta.setObjectName("Muted")
            cl.addWidget(meta)
            self.models_vbox.addWidget(card)

            bp_combos = []
            item = {
                "path": mdl_path,
                "root": root_dir,
                "name": os.path.basename(mdl_path),
                "stem": stem,
                "info": info,
                "vvd": vvd,
                "vtx": vtx,
                "checkbox": chk,
                "bp_sel": {bpi: 0 for bpi in range(len(info["bodyparts"]))},
            }
            self.mdl_items.append(item)
            self._append_log(f"  • {item['name']} ({len(info['bones'])} huesos, {len(info['skin_families'])} skins)")

        self.models_vbox.addStretch()
        if self.mdl_items:
            first_stem = self.mdl_items[0]["stem"].replace(" ", "_")
            self.out_edit.setText(os.path.join(DEFAULT_SKINS_DIR, f"{first_stem}.glb"))
            self._rebuild_right_panel()

    def _rebuild_right_panel(self):
        selected = [it for it in self.mdl_items if it["checkbox"].isChecked()]
        self._clear_layout(self.bp_vbox)

        if not selected:
            self.bp_vbox.addWidget(QLabel("Marca al menos un modelo .mdl a la izquierda."))
            self.bp_vbox.addStretch()
            self.viewer.set_preview_meshes([])
            self.pv_status.setText("Sin modelo")
            return

        # Update skin combo without double-triggering
        self.skin_combo.blockSignals(True)
        prev_skin = max(0, self.skin_combo.currentIndex())
        self.skin_combo.clear()
        ref_info = max(selected, key=lambda it: len(it["info"]["skin_families"]))["info"]
        for sfi, row in enumerate(ref_info["skin_families"]):
            preview = [ref_info["textures"][t] for t in row[:4] if t < len(ref_info["textures"])]
            self.skin_combo.addItem(f"Skin {sfi} — {', '.join(preview)}")
        self.skin_combo.setCurrentIndex(min(prev_skin, max(0, self.skin_combo.count() - 1)))
        self.skin_combo.blockSignals(False)

        for it in selected:
            hdr = QLabel(f"Modelo: {it['name']} ({len(it['info']['bodyparts'])} partes)")
            hdr.setStyleSheet("background: #173447; color: #f4ca4c; font-weight: bold; padding: 5px 8px; border-radius: 4px;")
            self.bp_vbox.addWidget(hdr)

            grid_w = QWidget()
            grid = QGridLayout(grid_w)
            grid.setContentsMargins(4, 2, 4, 6)
            grid.setSpacing(5)
            for bpi, bp in enumerate(it["info"]["bodyparts"]):
                lbl = QLabel(f"BP {bpi} — {bp['name']}:")
                grid.addWidget(lbl, bpi, 0)
                cb = QComboBox()
                for mi, m in enumerate(bp["models"]):
                    cb.addItem(f"{mi}: {m['name'] or '(vacío / ocultar)'}", mi)
                cb.setCurrentIndex(it["bp_sel"].get(bpi, 0))

                def _on_bp_change(idx, item_ref=it, bp_index=bpi, combo=cb):
                    item_ref["bp_sel"][bp_index] = int(combo.currentData())
                    self._schedule_preview_update()

                cb.currentIndexChanged.connect(_on_bp_change)
                grid.addWidget(cb, bpi, 1)
            grid.setColumnStretch(1, 1)
            self.bp_vbox.addWidget(grid_w)

        self.bp_vbox.addStretch()
        self._schedule_preview_update()

    def _schedule_preview_update(self):
        selected = [it for it in self.mdl_items if it["checkbox"].isChecked()]
        if not selected:
            self.viewer.set_preview_meshes([])
            return

        self.preview_gen += 1
        gen = self.preview_gen
        skin_idx = max(0, self.skin_combo.currentIndex())
        skip_mats = [s.strip() for s in self.skip_edit.text().split(",") if s.strip()]
        root_dir = selected[0]["root"]
        entries = [{"mdl": it["info"], "vvd": it["vvd"], "vtx": it["vtx"], "sel": dict(it["bp_sel"]), "root": it["root"]} for it in selected]
        self.pv_status.setText("Actualizando vista 3D...")

        def worker():
            try:
                meshes = build_preview_meshes(entries, root_dir, skin_idx=skin_idx, skip_mats=skip_mats)
                if gen != self.preview_gen:
                    return
                self.signals.preview_ready.emit(meshes, gen)

                # Decode any not-yet-decoded preview textures at 512px for crisp instant display
                for pm in meshes:
                    if not pm.vtf_path:
                        continue
                    tex_key = (pm.vtf_path, pm.eye_mode)
                    with self.tex_lock:
                        if tex_key in self.tex_decoded:
                            continue
                        self.tex_decoded.add(tex_key)
                    try:
                        png_bytes, _, _ = conv.decode_vtf_to_png_bytes(pm.vtf_path, max_tex=512, eye_mode=pm.eye_mode)
                        qimg = QImage.fromData(png_bytes, "PNG").convertToFormat(QImage.Format_RGBA8888)
                        self.signals.tex_ready.emit(pm.vtf_path, qimg)
                    except Exception as tex_ex:
                        self.signals.log.emit(f"[AVISO TEX] {os.path.basename(pm.vtf_path)}: {tex_ex}")
            except Exception as ex:
                self.signals.log.emit(f"[ERROR VISOR] {ex}")

        threading.Thread(target=worker, daemon=True).start()

    def _on_preview_ready(self, meshes, gen):
        if gen != self.preview_gen:
            return
        total_tris = sum(m.index_count // 3 for m in meshes)
        self.pv_status.setText(f"{total_tris:,} triángulos • {len(meshes)} materiales")
        self.viewer.set_preview_meshes(meshes)

    def _on_tex_ready(self, vtf_path, qimg):
        self.viewer.supply_texture_image(vtf_path, qimg)

    def _choose_output(self):
        cur = self.out_edit.text().strip() or os.path.join(DEFAULT_SKINS_DIR, "MiSkin.glb")
        init_dir = os.path.dirname(cur) if os.path.dirname(cur) else DEFAULT_SKINS_DIR
        os.makedirs(init_dir, exist_ok=True)
        path, _ = QFileDialog.getSaveFileName(self, "Guardar skin .glb", cur, "glTF Binary (*.glb)")
        if path:
            if not path.lower().endswith(".glb"):
                path += ".glb"
            self.out_edit.setText(path)

    def _start_convert(self):
        if self.converting:
            return
        selected = [it for it in self.mdl_items if it["checkbox"].isChecked()]
        if not selected:
            QMessageBox.warning(self, "Nada seleccionado", "Marca al menos un modelo .mdl a la izquierda.")
            return
        out_path = self.out_edit.text().strip()
        if not out_path:
            QMessageBox.warning(self, "Sin destino", "Elige una ruta de salida .glb.")
            return
        if not out_path.lower().endswith(".glb"):
            out_path += ".glb"
            self.out_edit.setText(out_path)

        skin_idx = max(0, self.skin_combo.currentIndex())
        tex_txt = self.tex_combo.currentText()
        max_tex = 2048 if "2048" in tex_txt else (1024 if "1024" in tex_txt else 512)
        skip_mats = [s.strip() for s in self.skip_edit.text().split(",") if s.strip()]
        root_dir = selected[0]["root"]
        entries = [{"mdl": it["info"], "vvd": it["vvd"], "vtx": it["vtx"], "sel": dict(it["bp_sel"]), "root": it["root"]} for it in selected]

        self.converting = True
        self.convert_btn.setEnabled(False)
        self.convert_btn.setText("Convirtiendo...")
        self._append_log(f"\n=== Exportando {out_path} (Skin {skin_idx}, máx. {max_tex}px) ===")

        def worker():
            try:
                class LogRedirect(io.TextIOBase):
                    def __init__(self, emit):
                        self.emit = emit
                        self.buf = ""
                    def write(self, s):
                        self.buf += s
                        while "\n" in self.buf:
                            line, self.buf = self.buf.split("\n", 1)
                            if line.strip():
                                self.emit(line)
                        return len(s)

                old_stdout = sys.stdout
                sys.stdout = LogRedirect(self.signals.log.emit)
                try:
                    conv.build_glb_multi(
                        entries, root_dir, out_path,
                        skin_idx=skin_idx, target_height=1.68, max_tex=max_tex, skip_mats=skip_mats,
                    )
                finally:
                    sys.stdout = old_stdout
                size_mb = os.path.getsize(out_path) / (1024 * 1024)
                self.signals.convert_done.emit(out_path, size_mb)
            except Exception as ex:
                self.signals.log.emit(f"[ERROR] {ex}")
                self.signals.convert_error.emit(str(ex))

        threading.Thread(target=worker, daemon=True).start()

    def _on_convert_done(self, out_path, size_mb):
        self.converting = False
        self.convert_btn.setEnabled(True)
        self.convert_btn.setText("Convertir a .GLB")
        QMessageBox.information(
            self, "Conversión completada",
            f"Skin generada con éxito:\n{out_path}\n\nTamaño: {size_mb:.2f} MB\n\nYa puedes seleccionarla en Project Moga → Armadura Superp. → Skins."
        )

    def _on_convert_error(self, err):
        self.converting = False
        self.convert_btn.setEnabled(True)
        self.convert_btn.setText("Convertir a .GLB")
        QMessageBox.critical(self, "Error en la conversión", err)

    def closeEvent(self, event):
        for td in self.temp_dirs:
            shutil.rmtree(td, ignore_errors=True)
        super().closeEvent(event)


def main():
    fmt = QSurfaceFormat()
    fmt.setVersion(3, 3)
    fmt.setProfile(QSurfaceFormat.CoreProfile)
    fmt.setDepthBufferSize(24)
    fmt.setSamples(4)
    QSurfaceFormat.setDefaultFormat(fmt)

    app = QApplication(sys.argv)
    win = SfmToGlbWindow()
    win.show()
    sys.exit(app.exec())


if __name__ == "__main__":
    main()
