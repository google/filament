#!/usr/bin/env python3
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

"""Unit and security tests for tools/taa/taa_viewer.py."""

from __future__ import annotations

import http.client
import json
from pathlib import Path
import re
import struct
import sys
import tempfile
import threading
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))

import taa_viewer  # noqa: E402


def _make_tiny_npy(shape: tuple[int, ...] = (2, 2, 4), descr: str = "<f2") -> bytes:
    """Builds a minimal valid NumPy v1.0 .npy file using stdlib struct."""
    shape_str = "(" + ", ".join(str(d) for d in shape) + ("," if len(shape) == 1 else "") + ")"
    hdr = f"{{'descr': '{descr}', 'fortran_order': False, 'shape': {shape_str}, }}"
    preamble_len = 10
    pad_len = (64 - ((preamble_len + len(hdr) + 1) % 64)) % 64
    hdr_bytes = (hdr + (" " * pad_len) + "\n").encode("latin1")
    count = 1
    for d in shape:
        count *= d
    elem_fmt = "e" if descr == "<f2" else "f"
    payload = struct.pack(f"<{count}{elem_fmt}", *([0.5] * count))
    return b"\x93NUMPY\x01\x00" + struct.pack("<H", len(hdr_bytes)) + hdr_bytes + payload


def _make_tiny_png(r: int = 64, g: int = 128, b: int = 200) -> bytes:
    """Builds a minimal valid 2x2 RGBA PNG in memory using stdlib struct + zlib."""
    width, height = 2, 2
    row = b"\x00" + bytes([r, g, b, 255]) * width
    raw = row * height

    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(raw))
        + chunk(b"IEND", b"")
    )


def _write_mock_run(
    root: Path,
    name: str,
    *,
    label: str,
    edge_frames: list[float],
    spatial_db: float = 31.0,
    reference_filter: str = "box",
) -> tuple[Path, Path]:
    dump_dir = root / f"dump_{name}"
    sc_dir = dump_dir / "boombox_obj_spin_x2"
    sc_dir.mkdir(parents=True, exist_ok=True)
    png_bytes = _make_tiny_png()
    for k in range(len(edge_frames)):
        (sc_dir / f"capture_{k:02d}.png").write_bytes(png_bytes)
        (sc_dir / f"reference_{k:02d}.png").write_bytes(png_bytes)
        (sc_dir / f"diff_{k:02d}.png").write_bytes(png_bytes)
    (sc_dir / "mask.png").write_bytes(png_bytes)

    records = [
        {"regime": "boombox_obj_spin", "upscaling": 2, "metric": "edge_rmse_mean", "value": sum(edge_frames) / len(edge_frames)},
        {"regime": "perf_boombox_obj_spin", "upscaling": 2, "metric": "upscaler_gpu_ms_p50", "value": 0.78},
    ]
    for k, val in enumerate(edge_frames):
        records.append(
            {"regime": "boombox_obj_spin", "upscaling": 2, "metric": f"edge_rmse_frame_{k}", "value": val}
        )

    payload = {
        "label": label,
        "dump_directory": f"dump_{name}",
        "benchmark": True,
        "perf": True,
        "size": 512,
        "width": 512,
        "height": 512,
        "warmup_frames": 64,
        "capture_frames": len(edge_frames),
        "reference_filter": reference_filter,
        "reference_samples": 32,
        "benchmark_summary": [
            {
                "upscaling": 2,
                "spatial_quality_db": spatial_db,
                "temporal_stability_db": 33.5,
                "motion_robustness_db": 28.4,
                "perf_upscaler_gpu_ms": 0.78,
                "cts_valid": True,
            }
        ],
        "records": records,
    }
    json_path = root / f"taa_{name}.json"
    json_path.write_text(json.dumps(payload), encoding="utf-8")
    res_payload = dict(payload)
    res_payload["dump_directory"] = "."
    (dump_dir / "results.json").write_text(json.dumps(res_payload), encoding="utf-8")
    return json_path, dump_dir


class TaaViewerTest(unittest.TestCase):
    def test_discovery_and_manifest_schedule_warnings(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            base_frames = [0.050] * 8
            cand_frames = [0.050, 0.050, 0.072, 0.080, 0.091, 0.075, 0.050, 0.050]
            _write_mock_run(
                root,
                "default",
                label="Filament TAA",
                edge_frames=base_frames,
                spatial_db=31.0,
                reference_filter="box",
            )
            _write_mock_run(
                root,
                "candidate",
                label="Candidate Upscaler",
                edge_frames=cand_frames,
                spatial_db=32.1,
                reference_filter="lanczos",
            )

            # Discovering from parent folder deduplicates taa_*.json and dump_*/results.json
            runs = taa_viewer.discover_runs([root])
            self.assertEqual(len(runs), 2)
            self.assertEqual(runs[0].label, "Filament TAA")
            self.assertEqual(runs[1].label, "Candidate Upscaler")

            manifest = taa_viewer.build_manifest(runs)
            self.assertEqual(len(manifest["scenarios"]), 1)
            self.assertEqual(manifest["scenarios"][0]["key"], "boombox_obj_spin_x2")

            # Paired perf_boombox_obj_spin metric folded into boombox_obj_spin_x2
            sc0 = manifest["runs"][0]["scenarios"]["boombox_obj_spin_x2"]
            self.assertAlmostEqual(sc0["scalars"]["upscaler_gpu_ms_p50"], 0.78)
            self.assertEqual(len(sc0["assets"]["frame_indices"]), 8)

            # Direct header field mismatch warning surfaced in manifest
            self.assertTrue(
                any("reference_filter" in w for w in manifest["schedule_warnings"]),
                f"Expected reference_filter mismatch warning, got {manifest['schedule_warnings']}",
            )

    def test_legacy_raw_dump_dir_discovery(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            dump = Path(tmp) / "raw_dump"
            sc = dump / "static_x1"
            sc.mkdir(parents=True)
            png = _make_tiny_png()
            (sc / "capture_00.png").write_bytes(png)
            (sc / "reference_00.png").write_bytes(png)

            runs = taa_viewer.discover_runs([dump])
            self.assertEqual(len(runs), 1)
            self.assertIn("static_x1", runs[0].scenarios)

    def test_non_loopback_host_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            jpath, _ = _write_mock_run(Path(tmp), "a", label="A", edge_frames=[0.04, 0.04])
            runs = taa_viewer.discover_runs([jpath])
            with self.assertRaises(ValueError):
                taa_viewer.create_server(runs, host="0.0.0.0", port=0)

    def test_http_security_headers_methods_and_traversal_defense(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            jpath, dump_dir = _write_mock_run(
                root, "a", label="Engine A", edge_frames=[0.04, 0.05]
            )
            secret_file = root / "outside.png"
            secret_file.write_bytes(_make_tiny_png(255, 0, 0))
            fake_png = dump_dir / "boombox_obj_spin_x2" / "not_a_png.png"
            fake_png.write_text("not png magic bytes", encoding="utf-8")

            runs = taa_viewer.discover_runs([jpath])
            server = taa_viewer.create_server(runs, host="127.0.0.1", port=0)
            host, port = server.server_address[:2]
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                conn = http.client.HTTPConnection(host, port, timeout=5)

                # 1. GET / serves index.html with strict CSP and anti-framing headers
                conn.request("GET", "/")
                resp = conn.getresponse()
                body = resp.read()
                self.assertEqual(resp.status, 200)
                self.assertIn(b"taa_harness", body)
                self.assertIn("script-src 'self'", resp.getheader("Content-Security-Policy", ""))
                self.assertEqual(resp.getheader("X-Content-Type-Options"), "nosniff")
                self.assertEqual(resp.getheader("X-Frame-Options"), "DENY")

                # 2. Disallowed HTTP methods return 405
                for method in ("POST", "PUT", "DELETE", "PATCH"):
                    conn.request(method, "/api/manifest")
                    r_m = conn.getresponse()
                    r_m.read()
                    self.assertEqual(r_m.status, 405)

                # 3. Valid PNG route succeeds
                conn.request("GET", "/api/runs/run_0/image/boombox_obj_spin_x2/capture_00.png")
                r_img = conn.getresponse()
                img_bytes = r_img.read()
                self.assertEqual(r_img.status, 200)
                self.assertTrue(img_bytes.startswith(b"\x89PNG"))

                # 4. Path traversal & non-PNG magic byte attempts are rejected
                bad_paths = [
                    "/api/runs/run_0/image/..%2f/outside.png",
                    "/api/runs/run_0/image/boombox_obj_spin_x2/..%2f..%2foutside.png",
                    "/api/runs/run_0/image/boombox_obj_spin_x2/results.json",
                    "/api/runs/run_0/image/boombox_obj_spin_x2/not_a_png.png",
                    "/../../etc/passwd",
                ]
                for bp in bad_paths:
                    conn.request("GET", bp)
                    r_bad = conn.getresponse()
                    r_bad.read()
                    self.assertIn(r_bad.status, (400, 403, 404), f"Unexpected {r_bad.status} for {bp}")

                conn.close()
            finally:
                server.shutdown()
                server.server_close()

    def test_dev_bundle_discovery_api_and_security(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            jpath, dump_dir = _write_mock_run(
                root, "devrun", label="Dev Engine", edge_frames=[0.03, 0.04]
            )
            dev_dir = dump_dir / "boombox_obj_spin_x2" / "dev"
            dev_dir.mkdir(parents=True, exist_ok=True)

            npy_color = _make_tiny_npy((2, 2, 4), "<f2")
            npy_depth = _make_tiny_npy((2, 2), "<f4")
            png_preview = _make_tiny_png(120, 180, 240)
            (dev_dir / "warmup_03_color.npy").write_bytes(npy_color)
            (dev_dir / "capture_00_color.npy").write_bytes(npy_color)
            (dev_dir / "capture_00_depth.npy").write_bytes(npy_depth)
            (dev_dir / "capture_00_color.png").write_bytes(png_preview)

            # Malicious / malformed fixtures for security tests
            (root / "outside.npy").write_bytes(npy_color)
            (dev_dir / "not_an_npy.npy").write_text("spoofed npy bytes", encoding="utf-8")
            (dev_dir / "not_a_png.png").write_text("spoofed png bytes", encoding="utf-8")
            (dev_dir / "secret.txt").write_text("should never be served", encoding="utf-8")

            dev_manifest = {
                "schema_version": "1.0",
                "origin": "top-left",
                "capture_png_origin": "bottom-left",
                "scenario": "boombox_obj_spin_x2",
                "buffers": ["color", "depth"],
                "warmup_frames_captured": 1,
                "capture_frames_captured": 1,
                "frames": [
                    {
                        "key": "warmup_03",
                        "phase": "warmup",
                        "index": 3,
                        "files": {"color": {"npy": "warmup_03_color.npy"}},
                    },
                    {
                        "key": "capture_00",
                        "phase": "capture",
                        "index": 0,
                        "files": {
                            "color": {
                                "npy": "capture_00_color.npy",
                                "png": "capture_00_color.png",
                            },
                            "depth": {"npy": "capture_00_depth.npy"},
                        },
                    },
                ],
            }
            (dev_dir / "dev_frames.json").write_text(
                json.dumps(dev_manifest), encoding="utf-8"
            )

            # Also verify raw dump directory with ONLY dev/dev_frames.json is recognized
            dev_only_dump = root / "dev_only_dump"
            dev_only_sub = dev_only_dump / "static_x2" / "dev"
            dev_only_sub.mkdir(parents=True, exist_ok=True)
            (dev_only_sub / "dev_frames.json").write_text(
                json.dumps(dev_manifest), encoding="utf-8"
            )
            dev_only_runs = taa_viewer.discover_runs([dev_only_dump])
            self.assertEqual(len(dev_only_runs), 1)
            self.assertIn("static_x2", dev_only_runs[0].scenarios)

            runs = taa_viewer.discover_runs([jpath])
            manifest = taa_viewer.build_manifest(runs)
            self.assertTrue(manifest["has_dev"])
            sc_dev = manifest["runs"][0]["scenarios"]["boombox_obj_spin_x2"]["assets"]["dev"]
            self.assertIsNotNone(sc_dev)
            self.assertEqual(
                sc_dev["manifest_url"],
                "/api/runs/run_0/dev/boombox_obj_spin_x2/frames.json",
            )
            self.assertEqual(sc_dev["buffers"], ["color", "depth"])
            self.assertEqual(sc_dev["warmup_count"], 1)
            self.assertEqual(sc_dev["capture_count"], 1)

            server = taa_viewer.create_server(runs, host="127.0.0.1", port=0)
            host, port = server.server_address[:2]
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                conn = http.client.HTTPConnection(host, port, timeout=5)

                # 1. GET & HEAD dev frames.json
                conn.request("GET", sc_dev["manifest_url"])
                r_man = conn.getresponse()
                man_body = r_man.read()
                self.assertEqual(r_man.status, 200)
                self.assertEqual(r_man.getheader("X-Content-Type-Options"), "nosniff")
                self.assertEqual(r_man.getheader("X-Frame-Options"), "DENY")
                self.assertEqual(r_man.getheader("Cross-Origin-Resource-Policy"), "same-origin")
                self.assertIn("default-src 'none'", r_man.getheader("Content-Security-Policy", ""))
                parsed_man = json.loads(man_body.decode("utf-8"))
                self.assertEqual(parsed_man["origin"], "top-left")

                conn.request("HEAD", sc_dev["manifest_url"])
                r_man_h = conn.getresponse()
                self.assertEqual(r_man_h.read(), b"")
                self.assertEqual(r_man_h.status, 200)
                self.assertEqual(int(r_man_h.getheader("Content-Length", "0")), len(man_body))

                # 2. GET & HEAD valid .npy tensor
                tensor_url = sc_dev["tensor_url_prefix"] + "capture_00_color.npy"
                conn.request("GET", tensor_url)
                r_npy = conn.getresponse()
                npy_body = r_npy.read()
                self.assertEqual(r_npy.status, 200)
                self.assertEqual(r_npy.getheader("Content-Type"), "application/octet-stream")
                self.assertTrue(npy_body.startswith(b"\x93NUMPY"))
                self.assertEqual(npy_body, npy_color)

                conn.request("HEAD", tensor_url)
                r_npy_h = conn.getresponse()
                self.assertEqual(r_npy_h.read(), b"")
                self.assertEqual(r_npy_h.status, 200)
                self.assertEqual(int(r_npy_h.getheader("Content-Length", "0")), len(npy_color))

                # 3. GET valid dev .png preview
                preview_url = sc_dev["preview_url_prefix"] + "capture_00_color.png"
                conn.request("GET", preview_url)
                r_png = conn.getresponse()
                png_body = r_png.read()
                self.assertEqual(r_png.status, 200)
                self.assertEqual(r_png.getheader("Content-Type"), "image/png")
                self.assertTrue(png_body.startswith(b"\x89PNG"))

                # 4. Disallowed methods on dev routes -> 405
                for method in ("POST", "PUT", "DELETE"):
                    conn.request(method, tensor_url)
                    r_m = conn.getresponse()
                    r_m.read()
                    self.assertEqual(r_m.status, 405)

                # 5. Traversal, wrong extension, and spoofed magic bytes rejected
                bad_dev_paths = [
                    "/api/runs/run_0/dev/boombox_obj_spin_x2/tensor/..%2f..%2f..%2foutside.npy",
                    "/api/runs/run_0/dev/..%2fboombox_obj_spin_x2/frames.json",
                    "/api/runs/run_0/dev/boombox_obj_spin_x2/tensor/secret.txt",
                    "/api/runs/run_0/dev/boombox_obj_spin_x2/tensor/dev_frames.json",
                    "/api/runs/run_0/dev/boombox_obj_spin_x2/tensor/capture_00_color.png",
                    "/api/runs/run_0/dev/boombox_obj_spin_x2/tensor/not_an_npy.npy",
                    "/api/runs/run_0/dev/boombox_obj_spin_x2/preview/capture_00_color.npy",
                    "/api/runs/run_0/dev/boombox_obj_spin_x2/preview/not_a_png.png",
                    "/api/runs/run_0/dev/boombox_obj_spin_x2/preview/secret.txt",
                ]
                for bp in bad_dev_paths:
                    conn.request("GET", bp)
                    r_bad = conn.getresponse()
                    r_bad.read()
                    self.assertIn(
                        r_bad.status, (400, 403, 404), f"Unexpected {r_bad.status} for {bp}"
                    )

                conn.close()
            finally:
                server.shutdown()
                server.server_close()

    def test_frontend_avoids_unsafe_dom_sinks(self) -> None:
        js_path = Path(__file__).resolve().parent / "viewer" / "app.js"
        js_code = js_path.read_text(encoding="utf-8")
        # Strip comments before checking for unsafe sinks
        stripped = re.sub(r"//.*", "", js_code)
        stripped = re.sub(r"/\*[\s\S]*?\*/", "", stripped)
        forbidden = [
            "innerHTML",
            "outerHTML",
            "insertAdjacentHTML",
            "document.write",
            "eval(",
            "alert(",
            "confirm(",
            "prompt(",
        ]
        for token in forbidden:
            self.assertNotIn(token, stripped, f"Forbidden DOM/JS sink '{token}' found in app.js")


if __name__ == "__main__":
    unittest.main()
