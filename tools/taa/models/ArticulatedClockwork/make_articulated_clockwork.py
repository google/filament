#!/usr/bin/env python3
#
# Copyright (C) 2026 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Generate ArticulatedClockwork.glb -- Apache-2.0 procedural rigid multi-node
articulated PBR benchmark asset for taa_harness.

Features:
- 3-level rigid node hierarchy (no skins, no morph targets, zero glTF extensions):
    ClockworkRoot (chassis angled toward taa_harness camera at azimuth 60 deg)
      |-- BaseFrame (static textured machined housing & guide rail)
      |-- MainDriveGear (rotates +Z)
      |     `-- CrankArm (child: counter-oscillates +Z)
      |           `-- PlanetaryPinion (grandchild: spins -Z)
      |-- CounterGear (meshes with MainDriveGear, rotates -Z)
      |     `-- EccentricBlock (child: oscillates along local Y)
      |-- CrossheadShuttle (rigid horizontal translation along front rail)
      `-- EscapementPendulum (rocks around top-left pivot)
- Procedural 512x512 PBR textures (baseColor, metallicRoughness, tangent-space normal)
  for brushed brass, machined steel, and high-contrast enameled indicator markings.
- Smooth periodic 4.0s loop with strong, multi-directional rigid motion right from t = 0.0.
"""
import io
import json
import math
import os
import struct
import sys

import numpy as np
from PIL import Image


def make_textures(size=512):
    """Generate 3 procedural PBR textures (albedo, metallicRoughness, normal) in a 2x2 atlas:
      TL (u<0.5, v<0.5): Brushed brass with radial/grid markings & rivets
      TR (u>=0.5, v<0.5): Machined gunmetal steel with crisp bright stripes
      BL (u<0.5, v>=0.5): Crimson-white high-contrast enamel pattern
      BR (u>=0.5, v>=0.5): Cobalt/teal machined housing with specular ribs
    """
    y, x = np.mgrid[0:size, 0:size].astype(np.float32) / size
    half = 0.5
    lu = (x % half) * 2.0
    lv = (y % half) * 2.0
    q_right = x >= half
    q_bot = y >= half

    albedo = np.zeros((size, size, 3), dtype=np.float32)
    rough = np.full((size, size), 0.35, dtype=np.float32)
    metal = np.full((size, size), 0.85, dtype=np.float32)
    height = np.zeros((size, size), dtype=np.float32)

    rng = np.random.default_rng(42)
    streak_h = np.broadcast_to(rng.normal(0.0, 0.04, (size, 1)).astype(np.float32), (size, size))
    streak_v = np.broadcast_to(rng.normal(0.0, 0.04, (1, size)).astype(np.float32), (size, size))
    fine = rng.normal(0.0, 0.015, (size, size)).astype(np.float32)

    # Quadrant 0 (TL): Brushed brass with high-contrast dark engraved bars & rivets
    m0 = (~q_right) & (~q_bot)
    bar0 = ((np.floor(lu * 8.0) % 2) == 0) & (lv > 0.15) & (lv < 0.85)
    stripe0 = (np.abs(lv - 0.5) < 0.07) | (np.abs(lu - 0.5) < 0.05)
    rivet0 = (((lu * 4.0) % 1.0 - 0.5) ** 2 + ((lv * 4.0) % 1.0 - 0.5) ** 2) < 0.045
    base0 = np.stack([
        np.full((size, size), 0.82),
        np.full((size, size), 0.62),
        np.full((size, size), 0.24),
    ], axis=-1)
    base0[bar0] = [0.22, 0.16, 0.08]
    base0[stripe0] = [0.95, 0.85, 0.52]
    base0[rivet0] = [0.92, 0.90, 0.86]
    albedo[m0] = base0[m0] + streak_h[m0, None] * 0.6 + fine[m0, None]
    rough[m0] = np.where(bar0[m0], 0.52, np.where(rivet0[m0], 0.16, 0.26))
    metal[m0] = np.where(bar0[m0], 0.40, 0.92)
    height[m0] = np.where(rivet0[m0], 0.85, np.where(bar0[m0], -0.45, 0.15)) + streak_h[m0] * 2.0

    # Quadrant 1 (TR): Machined gunmetal steel with crisp diagonal white/amber stripes
    m1 = q_right & (~q_bot)
    diag1 = ((np.floor((lu + lv) * 6.0) % 2) == 0)
    groove1 = (np.abs((lu * 8.0) % 1.0 - 0.5) < 0.08)
    base1 = np.stack([
        np.full((size, size), 0.20),
        np.full((size, size), 0.24),
        np.full((size, size), 0.30),
    ], axis=-1)
    base1[diag1] = [0.78, 0.82, 0.88]
    base1[groove1] = [0.09, 0.11, 0.14]
    albedo[m1] = base1[m1] + streak_v[m1, None] * 0.5 + fine[m1, None]
    rough[m1] = np.where(diag1[m1], 0.22, 0.36)
    metal[m1] = np.where(diag1[m1], 0.88, 0.78)
    height[m1] = np.where(groove1[m1], -0.65, np.where(diag1[m1], 0.35, 0.0)) + streak_v[m1] * 1.8

    # Quadrant 2 (BL): Crimson & ivory enamel checker/stripe (high-contrast moving accents)
    m2 = (~q_right) & q_bot
    chk2 = ((np.floor(lu * 6.0) + np.floor(lv * 6.0)) % 2) == 0
    band2 = (np.abs(lv - 0.25) < 0.06) | (np.abs(lv - 0.75) < 0.06)
    base2 = np.stack([
        np.full((size, size), 0.72),
        np.full((size, size), 0.11),
        np.full((size, size), 0.10),
    ], axis=-1)
    base2[chk2] = [0.93, 0.91, 0.85]
    base2[band2] = [0.12, 0.12, 0.15]
    albedo[m2] = base2[m2] + fine[m2, None]
    rough[m2] = np.where(band2[m2], 0.20, 0.28)
    metal[m2] = np.where(band2[m2], 0.85, 0.15)
    height[m2] = np.where(band2[m2], 0.60, np.where(chk2[m2], 0.20, -0.20))

    # Quadrant 3 (BR): Cobalt/teal machined housing with machined grid & specular ribs
    m3 = q_right & q_bot
    rib3 = ((np.floor(lu * 10.0) % 2) == 0)
    cross3 = (np.abs((lv * 5.0) % 1.0 - 0.5) < 0.09)
    base3 = np.stack([
        np.full((size, size), 0.16),
        np.full((size, size), 0.34),
        np.full((size, size), 0.46),
    ], axis=-1)
    base3[rib3] = [0.30, 0.52, 0.64]
    base3[cross3] = [0.85, 0.78, 0.62]
    albedo[m3] = base3[m3] + streak_h[m3, None] * 0.4 + fine[m3, None]
    rough[m3] = np.where(cross3[m3], 0.18, 0.34)
    metal[m3] = np.where(cross3[m3], 0.92, 0.68)
    height[m3] = np.where(cross3[m3], 0.70, np.where(rib3[m3], 0.25, -0.25))

    albedo_u8 = np.clip(albedo * 255.0, 0, 255).astype(np.uint8)
    # glTF metallicRoughness: R=occlusion(1.0), G=roughness, B=metallic
    mr = np.zeros((size, size, 3), dtype=np.uint8)
    mr[:, :, 0] = 255
    mr[:, :, 1] = np.clip(rough * 255.0, 0, 255).astype(np.uint8)
    mr[:, :, 2] = np.clip(metal * 255.0, 0, 255).astype(np.uint8)

    # Tangent-space normal map from height field via central differences
    dhdx = (np.roll(height, -1, axis=1) - np.roll(height, 1, axis=1)) * 2.8
    dhdy = (np.roll(height, -1, axis=0) - np.roll(height, 1, axis=0)) * 2.8
    nx = -dhdx
    ny = -dhdy
    nz = np.ones_like(height)
    nlen = np.sqrt(nx * nx + ny * ny + nz * nz)
    nrm = np.stack([(nx / nlen) * 0.5 + 0.5, (ny / nlen) * 0.5 + 0.5, (nz / nlen) * 0.5 + 0.5], axis=-1)
    nrm_u8 = np.clip(nrm * 255.0, 0, 255).astype(np.uint8)

    def encode_png(arr):
        b = io.BytesIO()
        Image.fromarray(arr, mode="RGB").save(b, format="PNG", optimize=True)
        return b.getvalue()

    def encode_jpg(arr, q=92):
        b = io.BytesIO()
        Image.fromarray(arr, mode="RGB").save(b, format="JPEG", quality=q, subsampling=0)
        return b.getvalue()

    return (
        encode_jpg(albedo_u8, 92),
        encode_png(mr),
        encode_png(nrm_u8),
    )


class MeshBuilder:
    def __init__(self, quad_idx=0):
        # Quadrant UV offset inside 2x2 texture atlas
        self.u0 = 0.5 if (quad_idx in (1, 3)) else 0.0
        self.v0 = 0.5 if (quad_idx in (2, 3)) else 0.0
        self.pos = []
        self.nrm = []
        self.uv = []
        self.tan = []
        self.idx = []

    def _map_uv(self, u, v):
        # Keep strictly inside [0.02, 0.48] of quadrant to avoid mip bleed across quadrants
        u = max(0.0, min(1.0, float(u)))
        v = max(0.0, min(1.0, float(v)))
        return (self.u0 + 0.02 + u * 0.46, self.v0 + 0.02 + v * 0.46)

    def add_quad(self, p0, p1, p2, p3, n, uv0=(0, 0), uv1=(1, 0), uv2=(1, 1), uv3=(0, 1)):
        tx, ty, tz = p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]
        tl = math.sqrt(tx * tx + ty * ty + tz * tz) or 1.0
        t = (tx / tl, ty / tl, tz / tl, 1.0)
        base = len(self.pos)
        for p, uv in ((p0, uv0), (p1, uv1), (p2, uv2), (p3, uv3)):
            self.pos.append(p)
            self.nrm.append(n)
            self.uv.append(self._map_uv(uv[0], uv[1]))
            self.tan.append(t)
        self.idx.extend([base, base + 1, base + 2, base, base + 2, base + 3])

    def add_box(self, cx, cy, cz, sx, sy, sz):
        hx, hy, hz = sx * 0.5, sy * 0.5, sz * 0.5
        x0, x1 = cx - hx, cx + hx
        y0, y1 = cy - hy, cy + hy
        z0, z1 = cz - hz, cz + hz
        self.add_quad((x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1), (0, 0, 1))
        self.add_quad((x1, y0, z0), (x0, y0, z0), (x0, y1, z0), (x1, y1, z0), (0, 0, -1))
        self.add_quad((x1, y0, z1), (x1, y0, z0), (x1, y1, z0), (x1, y1, z1), (1, 0, 0))
        self.add_quad((x0, y0, z0), (x0, y0, z1), (x0, y1, z1), (x0, y1, z0), (-1, 0, 0))
        self.add_quad((x0, y1, z1), (x1, y1, z1), (x1, y1, z0), (x0, y1, z0), (0, 1, 0))
        self.add_quad((x0, y0, z0), (x1, y0, z0), (x1, y0, z1), (x0, y0, z1), (0, -1, 0))

    def add_gear(self, r_inner, r_outer, thickness, num_teeth=16, tooth_h=0.14, z_center=0.0):
        """Solid toothed gear wheel centered at (0,0,z_center) with face in XY plane."""
        hz = thickness * 0.5
        z0, z1 = z_center - hz, z_center + hz
        segs = num_teeth * 4
        ring_pts = []
        for i in range(segs):
            ang = (i / segs) * 2.0 * math.pi
            sub = i % 4
            r = r_outer + tooth_h if sub in (1, 2) else r_outer
            ring_pts.append((r * math.cos(ang), r * math.sin(ang), r_inner * math.cos(ang), r_inner * math.sin(ang), ang))

        for i in range(segs):
            j = (i + 1) % segs
            ox0, oy0, ix0, iy0, a0 = ring_pts[i]
            ox1, oy1, ix1, iy1, a1 = ring_pts[j]
            u0, u1 = i / segs, (i + 1) / segs
            self.add_quad(
                (ix0, iy0, z1), (ox0, oy0, z1), (ox1, oy1, z1), (ix1, iy1, z1),
                (0, 0, 1), (0.0, u0), (1.0, u0), (1.0, u1), (0.0, u1)
            )
            self.add_quad(
                (ix1, iy1, z0), (ox1, oy1, z0), (ox0, oy0, z0), (ix0, iy0, z0),
                (0, 0, -1), (0.0, u1), (1.0, u1), (1.0, u0), (0.0, u0)
            )
            dx, dy = ox1 - ox0, oy1 - oy0
            dl = math.hypot(dx, dy) or 1.0
            nx, ny = dy / dl, -dx / dl
            self.add_quad(
                (ox0, oy0, z0), (ox1, oy1, z0), (ox1, oy1, z1), (ox0, oy0, z1),
                (nx, ny, 0.0), (u0, 0.0), (u1, 0.0), (u1, 1.0), (u0, 1.0)
            )
            if r_inner > 0.01:
                dx2, dy2 = ix1 - ix0, iy1 - iy0
                dl2 = math.hypot(dx2, dy2) or 1.0
                nx2, ny2 = -dy2 / dl2, dx2 / dl2
                self.add_quad(
                    (ix1, iy1, z0), (ix0, iy0, z0), (ix0, iy0, z1), (ix1, iy1, z1),
                    (nx2, ny2, 0.0), (u1, 0.0), (u0, 0.0), (u0, 1.0), (u1, 1.0)
                )

    def add_spokes(self, r_hub, r_rim, spoke_w, thickness, count=4, z_center=0.0):
        self.add_gear(0.0, r_hub, thickness * 1.35, num_teeth=6, tooth_h=0.0, z_center=z_center)
        for k in range(count):
            ang = k * (2.0 * math.pi / count)
            ca, sa = math.cos(ang), math.sin(ang)
            nx, ny = -sa * (spoke_w * 0.5), ca * (spoke_w * 0.5)
            hz = thickness * 0.42
            z0, z1 = z_center - hz, z_center + hz
            p_a = (ca * r_hub + nx, sa * r_hub + ny)
            p_b = (ca * r_rim + nx, sa * r_rim + ny)
            p_c = (ca * r_rim - nx, sa * r_rim - ny)
            p_d = (ca * r_hub - nx, sa * r_hub - ny)
            self.add_quad((p_d[0], p_d[1], z1), (p_c[0], p_c[1], z1), (p_b[0], p_b[1], z1), (p_a[0], p_a[1], z1), (0, 0, 1))
            self.add_quad((p_a[0], p_a[1], z0), (p_b[0], p_b[1], z0), (p_c[0], p_c[1], z0), (p_d[0], p_d[1], z0), (0, 0, -1))
            self.add_quad((p_a[0], p_a[1], z0), (p_a[0], p_a[1], z1), (p_b[0], p_b[1], z1), (p_b[0], p_b[1], z0), (-sa, ca, 0))
            self.add_quad((p_c[0], p_c[1], z0), (p_c[0], p_c[1], z1), (p_d[0], p_d[1], z1), (p_d[0], p_d[1], z0), (sa, -ca, 0))


def quat_z(rad):
    return [0.0, 0.0, math.sin(rad * 0.5), math.cos(rad * 0.5)]


def quat_y(rad):
    return [0.0, math.sin(rad * 0.5), 0.0, math.cos(rad * 0.5)]


def build_glb(out_path):
    alb_tex_b, mr_tex_b, nrm_tex_b = make_textures(512)

    # 0: BaseFrame (static chassis + backplate + guide rail) - BR cobalt/teal
    m_base = MeshBuilder(quad_idx=3)
    m_base.add_box(0.0, 0.0, -0.34, 2.30, 1.95, 0.14)
    m_base.add_box(0.0, -0.78, 0.05, 2.20, 0.16, 0.22)
    m_base.add_box(-0.98, 0.0, -0.14, 0.18, 1.80, 0.26)
    m_base.add_box(0.98, 0.0, -0.14, 0.18, 1.80, 0.26)

    # 1: MainDriveGear (brass, center-left) - TL brass
    m_main = MeshBuilder(quad_idx=0)
    m_main.add_gear(0.42, 0.62, 0.22, num_teeth=16, tooth_h=0.11, z_center=0.0)
    m_main.add_spokes(0.18, 0.44, 0.13, 0.20, count=5, z_center=0.0)

    # 2: CrankArm (child of MainDriveGear) - TR gunmetal steel stripes
    m_crank = MeshBuilder(quad_idx=1)
    m_crank.add_box(0.32, 0.0, 0.0, 0.72, 0.20, 0.16)
    m_crank.add_box(0.0, 0.0, 0.02, 0.24, 0.24, 0.20)

    # 3: PlanetaryPinion (grandchild of MainDriveGear via CrankArm) - BL crimson/ivory
    m_pinion = MeshBuilder(quad_idx=2)
    m_pinion.add_gear(0.08, 0.24, 0.18, num_teeth=10, tooth_h=0.07, z_center=0.0)
    m_pinion.add_box(0.0, 0.0, 0.05, 0.16, 0.36, 0.10)

    # 4: CounterGear (upper-right, counter-rotating) - TR gunmetal steel
    m_counter = MeshBuilder(quad_idx=1)
    m_counter.add_gear(0.24, 0.44, 0.22, num_teeth=12, tooth_h=0.10, z_center=0.0)
    m_counter.add_spokes(0.14, 0.26, 0.11, 0.20, count=4, z_center=0.0)

    # 5: EccentricBlock (child of CounterGear) - BL crimson/ivory
    m_ecc = MeshBuilder(quad_idx=2)
    m_ecc.add_box(0.0, 0.0, 0.0, 0.30, 0.22, 0.18)

    # 6: CrossheadShuttle (rigid horizontal sliding block on front rail) - BL crimson/ivory
    m_shuttle = MeshBuilder(quad_idx=2)
    m_shuttle.add_box(0.0, 0.0, 0.0, 0.56, 0.34, 0.26)
    m_shuttle.add_box(0.0, 0.22, 0.02, 0.22, 0.18, 0.22)

    # 7: EscapementPendulum (top swinging arm + solid bob) - TL brass
    m_pend = MeshBuilder(quad_idx=0)
    m_pend.add_box(0.0, -0.34, 0.0, 0.16, 0.68, 0.14)
    m_pend.add_gear(0.0, 0.22, 0.20, num_teeth=8, tooth_h=0.05, z_center=0.0)
    m_pend.add_box(0.0, -0.68, 0.02, 0.38, 0.28, 0.20)

    meshes_src = [m_base, m_main, m_crank, m_pinion, m_counter, m_ecc, m_shuttle, m_pend]
    mesh_names = [
        "BaseFrame", "MainDriveGear", "CrankArm", "PlanetaryPinion",
        "CounterGear", "EccentricBlock", "CrossheadShuttle", "EscapementPendulum"
    ]

    blob = bytearray()
    buffer_views = []
    accessors = []
    gltf_meshes = []

    def append_bytes(b, target=None):
        while len(blob) % 4:
            blob.append(0)
        off = len(blob)
        blob.extend(b)
        bv = {"buffer": 0, "byteOffset": off, "byteLength": len(b)}
        if target is not None:
            bv["target"] = target
        idx = len(buffer_views)
        buffer_views.append(bv)
        return idx

    for name, mb in zip(mesh_names, meshes_src):
        pos_b = b"".join(struct.pack("<3f", *p) for p in mb.pos)
        nrm_b = b"".join(struct.pack("<3f", *n) for n in mb.nrm)
        uv_b = b"".join(struct.pack("<2f", *u) for u in mb.uv)
        tan_b = b"".join(struct.pack("<4f", *t) for t in mb.tan)
        idx_b = b"".join(struct.pack("<I", i) for i in mb.idx)

        bv_pos = append_bytes(pos_b, 34962)
        bv_nrm = append_bytes(nrm_b, 34962)
        bv_uv = append_bytes(uv_b, 34962)
        bv_tan = append_bytes(tan_b, 34962)
        bv_idx = append_bytes(idx_b, 34963)

        pmin = [min(p[k] for p in mb.pos) for k in range(3)]
        pmax = [max(p[k] for p in mb.pos) for k in range(3)]

        a_pos = len(accessors)
        accessors.append({"bufferView": bv_pos, "componentType": 5126, "count": len(mb.pos), "type": "VEC3", "min": pmin, "max": pmax})
        a_nrm = len(accessors)
        accessors.append({"bufferView": bv_nrm, "componentType": 5126, "count": len(mb.nrm), "type": "VEC3"})
        a_uv = len(accessors)
        accessors.append({"bufferView": bv_uv, "componentType": 5126, "count": len(mb.uv), "type": "VEC2"})
        a_tan = len(accessors)
        accessors.append({"bufferView": bv_tan, "componentType": 5126, "count": len(mb.tan), "type": "VEC4"})
        a_idx = len(accessors)
        accessors.append({"bufferView": bv_idx, "componentType": 5125, "count": len(mb.idx), "type": "SCALAR"})

        gltf_meshes.append({
            "name": name,
            "primitives": [{
                "attributes": {"POSITION": a_pos, "NORMAL": a_nrm, "TEXCOORD_0": a_uv, "TANGENT": a_tan},
                "indices": a_idx,
                "material": 0,
            }]
        })

    bv_alb = append_bytes(alb_tex_b)
    bv_mr = append_bytes(mr_tex_b)
    bv_nrm_tex = append_bytes(nrm_tex_b)

    # Keyframe animation (4.0s exact seamless loop at 60 Hz = 241 samples, active motion from t=0)
    DURATION = 4.0
    STEPS = 240
    times = [DURATION * i / STEPS for i in range(STEPS + 1)]
    bv_time = append_bytes(b"".join(struct.pack("<f", t) for t in times))
    a_time = len(accessors)
    accessors.append({"bufferView": bv_time, "componentType": 5126, "count": len(times), "type": "SCALAR", "min": [0.0], "max": [DURATION]})

    def add_vec3_track(vals):
        bv = append_bytes(b"".join(struct.pack("<3f", *v) for v in vals))
        ai = len(accessors)
        accessors.append({"bufferView": bv, "componentType": 5126, "count": len(vals), "type": "VEC3"})
        return ai

    def add_quat_track(vals):
        bv = append_bytes(b"".join(struct.pack("<4f", *v) for v in vals))
        ai = len(accessors)
        accessors.append({"bufferView": bv, "componentType": 5126, "count": len(vals), "type": "VEC4"})
        return ai

    main_rot = [quat_z(2.0 * math.pi * (t / DURATION)) for t in times]
    crank_rot = [quat_z(0.80 * math.sin(2.0 * math.pi * 2.0 * (t / DURATION))) for t in times]
    pinion_rot = [quat_z(-3.0 * 2.0 * math.pi * (t / DURATION)) for t in times]
    counter_rot = [quat_z(-2.0 * math.pi * 2.0 * (t / DURATION)) for t in times]
    ecc_tr = [(0.0, 0.20 + 0.16 * math.sin(2.0 * math.pi * 2.0 * (t / DURATION)), 0.18) for t in times]
    shuttle_tr = [(0.68 * math.sin(2.0 * math.pi * 2.0 * (t / DURATION)), -0.68, 0.22) for t in times]
    pend_rot = [quat_z(0.62 * math.sin(2.0 * math.pi * 2.0 * (t / DURATION))) for t in times]

    tracks = [
        (2, "rotation", add_quat_track(main_rot)),
        (3, "rotation", add_quat_track(crank_rot)),
        (4, "rotation", add_quat_track(pinion_rot)),
        (5, "rotation", add_quat_track(counter_rot)),
        (6, "translation", add_vec3_track(ecc_tr)),
        (7, "translation", add_vec3_track(shuttle_tr)),
        (8, "rotation", add_quat_track(pend_rot)),
    ]

    samplers = []
    channels = []
    for node_i, path, out_acc in tracks:
        si = len(samplers)
        samplers.append({"input": a_time, "interpolation": "LINEAR", "output": out_acc})
        channels.append({"sampler": si, "target": {"node": node_i, "path": path}})

    # Face camera at azimuth 60 deg (slightly angled 48 deg for 3D depth & bevel parallax)
    root_rot = quat_y(math.radians(48.0))
    nodes = [
        {"name": "ClockworkRoot", "rotation": root_rot, "children": [1, 2, 5, 7, 8]},
        {"name": "BaseFrame", "mesh": 0},
        {"name": "MainDriveGear", "mesh": 1, "translation": [-0.28, 0.05, -0.02], "children": [3]},
        {"name": "CrankArm", "mesh": 2, "translation": [0.42, 0.0, 0.18], "children": [4]},
        {"name": "PlanetaryPinion", "mesh": 3, "translation": [0.58, 0.0, 0.16]},
        {"name": "CounterGear", "mesh": 4, "translation": [0.66, 0.34, -0.02], "children": [6]},
        {"name": "EccentricBlock", "mesh": 5, "translation": [0.0, 0.20, 0.18]},
        {"name": "CrossheadShuttle", "mesh": 6, "translation": [0.0, -0.68, 0.22]},
        {"name": "EscapementPendulum", "mesh": 7, "translation": [-0.66, 0.72, 0.20]},
    ]

    g = {
        "asset": {
            "version": "2.0",
            "generator": "make_articulated_clockwork.py (Apache-2.0)",
            "copyright": "Copyright (C) 2026 The Android Open Source Project, Apache-2.0",
        },
        "scene": 0,
        "scenes": [{"name": "ArticulatedClockwork", "nodes": [0]}],
        "nodes": nodes,
        "meshes": gltf_meshes,
        "materials": [{
            "name": "ClockworkPBR",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "metallicRoughnessTexture": {"index": 1},
                "metallicFactor": 1.0,
                "roughnessFactor": 1.0,
            },
            "normalTexture": {"index": 2, "scale": 1.0},
        }],
        "textures": [
            {"sampler": 0, "source": 0},
            {"sampler": 0, "source": 1},
            {"sampler": 0, "source": 2},
        ],
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 10497}],
        "images": [
            {"bufferView": bv_alb, "mimeType": "image/jpeg", "name": "clockwork_albedo"},
            {"bufferView": bv_mr, "mimeType": "image/png", "name": "clockwork_mr"},
            {"bufferView": bv_nrm_tex, "mimeType": "image/png", "name": "clockwork_normal"},
        ],
        "animations": [{"name": "ClockworkCycle", "channels": channels, "samplers": samplers}],
        "accessors": accessors,
        "bufferViews": buffer_views,
        "buffers": [{"byteLength": len(blob)}],
    }

    js = json.dumps(g, separators=(",", ":")).encode("utf-8")
    while len(js) % 4:
        js += b" "
    while len(blob) % 4:
        blob.append(0)
    total = 12 + 8 + len(js) + 8 + len(blob)
    with open(out_path, "wb") as f:
        f.write(struct.pack("<4sII", b"glTF", 2, total))
        f.write(struct.pack("<II", len(js), 0x4E4F534A))
        f.write(js)
        f.write(struct.pack("<II", len(blob), 0x004E4942))
        f.write(blob)
    total_tris = sum(len(m.idx) // 3 for m in meshes_src)
    print(f"Generated {out_path}: {total/1024:.1f} KiB, {len(nodes)} nodes (7 animated in 3-level hierarchy), {len(gltf_meshes)} meshes, {total_tris} tris")


if __name__ == "__main__":
    default_out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ArticulatedClockwork.glb")
    build_glb(sys.argv[1] if len(sys.argv) > 1 else default_out)
