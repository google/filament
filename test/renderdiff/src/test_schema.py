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

import json
import os
import struct
import sys
import tempfile
import types
import unittest

import commit_msg
import compare
import renderers
import results as results_mod
import test_config
import update_golden
import utils
import web_renderer


class TestSchemaInvariants(unittest.TestCase):
    """Unit tests validating schema rules, constraints, and mutual exclusivity invariants."""

    def test_valid_gltf_test(self):
        data = {
            "name": "SuiteGltf",
            "renderers": ["desktop-opengl"],
            "presets": [
                {
                    "name": "BasePreset",
                    "tolerance": {"maxAbsDiff": 0.02, "maxFailingPixelsFraction": 0.001},
                    "gltf_test": {
                        "rendering": {"camera.focalLength": 35.0}
                    }
                }
            ],
            "tests": [
                {
                    "name": "Test1",
                    "apply_presets": ["BasePreset"],
                    "gltf_test": {
                        "models": ["Box"],
                        "rendering": {"lighting.iblIntensity": 1.0}
                    }
                }
            ]
        }
        cfg = test_config.RenderTestConfig(data)
        self.assertEqual(len(cfg.tests), 1)
        test = cfg.tests[0]
        self.assertTrue(test.is_gltf_test)
        self.assertFalse(test.is_sample_test)
        self.assertEqual(test.gltf_test.models, ["Box"])
        self.assertEqual(test.gltf_test.rendering["camera.focalLength"], 35.0)
        self.assertEqual(test.gltf_test.rendering["lighting.iblIntensity"], 1.0)
        self.assertIsNotNone(test.tolerance)

    def test_valid_sample_test(self):
        data = {
            "name": "SuiteSample",
            "renderers": ["desktop-vulkan"],
            "presets": [
                {
                    "name": "SamplePreset",
                    "sample_test": {
                        "warmup_frames": 15,
                        "fixed_timestep": 0.0333,
                        "args": ["--window-size", "512x512"]
                    }
                }
            ],
            "tests": [
                {
                    "name": "SampleTest1",
                    "apply_presets": ["SamplePreset"],
                    "sample_test": {
                        "executable": "hellopbr",
                        "args": ["--split-view"]
                    }
                }
            ]
        }
        cfg = test_config.RenderTestConfig(data)
        self.assertEqual(len(cfg.tests), 1)
        test = cfg.tests[0]
        self.assertFalse(test.is_gltf_test)
        self.assertTrue(test.is_sample_test)
        self.assertEqual(test.sample_test.executable, "hellopbr")
        self.assertEqual(test.sample_test.target, "hellopbr")
        self.assertEqual(test.sample_test.warmup_frames, 15)
        self.assertAlmostEqual(test.sample_test.fixed_timestep, 0.0333)
        self.assertEqual(test.sample_test.args, ["--window-size", "512x512", "--split-view"])

    def test_mutually_exclusive_test_blocks(self):
        # A test cannot have both gltf_test and sample_test
        data = {
            "name": "InvalidSuite",
            "renderers": ["desktop-opengl"],
            "tests": [
                {
                    "name": "ConflictingTest",
                    "gltf_test": {"rendering": {}},
                    "sample_test": {"executable": "hellopbr"}
                }
            ]
        }
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(data)

    def test_missing_test_blocks(self):
        # A test must have at least one test block
        data = {
            "name": "InvalidSuite",
            "renderers": ["desktop-opengl"],
            "tests": [
                {
                    "name": "EmptyTest"
                }
            ]
        }
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(data)

    def test_cross_type_preset_conflict(self):
        # gltf_test cannot apply sample_test preset
        data_gltf_with_sample_preset = {
            "name": "ConflictSuite1",
            "renderers": ["desktop-opengl"],
            "presets": [
                {
                    "name": "SampleP",
                    "sample_test": {"args": ["--headless"]}
                }
            ],
            "tests": [
                {
                    "name": "GltfTest",
                    "apply_presets": ["SampleP"],
                    "gltf_test": {"rendering": {}}
                }
            ]
        }
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(data_gltf_with_sample_preset)

        # sample_test cannot apply gltf_test preset
        data_sample_with_gltf_preset = {
            "name": "ConflictSuite2",
            "renderers": ["desktop-opengl"],
            "presets": [
                {
                    "name": "GltfP",
                    "gltf_test": {"rendering": {"view.dithering": "NONE"}}
                }
            ],
            "tests": [
                {
                    "name": "SampleTest",
                    "apply_presets": ["GltfP"],
                    "sample_test": {"executable": "hellotriangle"}
                }
            ]
        }
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(data_sample_with_gltf_preset)

    def test_universal_tolerance_preset(self):
        # Pure tolerance preset can be applied to both gltf_test and sample_test
        data = {
            "name": "ToleranceSuite",
            "renderers": ["desktop-opengl"],
            "presets": [
                {
                    "name": "CommonTol",
                    "tolerance": {"maxAbsDiff": 0.0196, "maxFailingPixelsFraction": 0.001}
                }
            ],
            "tests": [
                {
                    "name": "GltfTest",
                    "apply_presets": ["CommonTol"],
                    "gltf_test": {"rendering": {}}
                },
                {
                    "name": "SampleTest",
                    "apply_presets": ["CommonTol"],
                    "sample_test": {"executable": "suzanne"}
                }
            ]
        }
        cfg = test_config.RenderTestConfig(data)
        self.assertEqual(len(cfg.tests), 2)
        self.assertIsNotNone(cfg.tests[0].tolerance)
        self.assertIsNotNone(cfg.tests[1].tolerance)

    def test_preset_renderers(self):
        # Renderers resolve as: test > last preset that sets them > root default.
        data = {
            "name": "RendererSuite",
            "renderers": ["desktop-opengl", "web-webgl"],
            "presets": [
                {"name": "Desktop", "renderers": ["desktop-opengl"]},
                {"name": "Vulkan", "renderers": ["desktop-vulkan"]},
                {"name": "NoRenderers", "sample_test": {"warmup_frames": 1}}
            ],
            "tests": [
                {
                    "name": "Default",
                    "sample_test": {"executable": "suzanne"}
                },
                {
                    "name": "FromPreset",
                    "apply_presets": ["Desktop", "NoRenderers"],
                    "sample_test": {"executable": "suzanne"}
                },
                {
                    "name": "LastPresetWins",
                    "apply_presets": ["Desktop", "Vulkan"],
                    "sample_test": {"executable": "suzanne"}
                },
                {
                    "name": "TestWins",
                    "apply_presets": ["Desktop"],
                    "renderers": ["desktop-webgpu"],
                    "sample_test": {"executable": "suzanne"}
                }
            ]
        }
        cfg = test_config.RenderTestConfig(data)
        got = {t.name: t.renderers for t in cfg.tests}
        self.assertEqual(got, {
            "Default": ["desktop-opengl", "web-webgl"],
            "FromPreset": ["desktop-opengl"],
            "LastPresetWins": ["desktop-vulkan"],
            "TestWins": ["desktop-webgpu"],
        })

    def test_reject_invalid_preset_renderers(self):
        data = {
            "name": "BadRenderers",
            "renderers": ["desktop-opengl"],
            "presets": [{"name": "Bad", "renderers": "desktop-opengl"}],
            "tests": []
        }
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(data)

    def test_reject_legacy_flat_test(self):
        # Tests using legacy root-level 'rendering' or 'models' must be rejected
        data = {
            "name": "LegacySuite",
            "renderers": ["desktop-opengl"],
            "tests": [
                {
                    "name": "LegacyTest",
                    "models": ["Box"],
                    "rendering": {"camera.focalLength": 35.0}
                }
            ]
        }
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(data)

    def test_reject_legacy_flat_preset(self):
        # Presets using legacy root-level 'rendering' or 'models' must be rejected
        data = {
            "name": "LegacyPresetSuite",
            "renderers": ["desktop-opengl"],
            "presets": [
                {
                    "name": "LegacyPreset",
                    "models": ["Box"],
                    "rendering": {}
                }
            ],
            "tests": [
                {
                    "name": "Test1",
                    "gltf_test": {"rendering": {}}
                }
            ]
        }
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(data)

    def test_reject_legacy_root_model_search_paths(self):
        # Suites using legacy root-level 'model_search_paths' must be rejected
        data = {
            "name": "LegacyRootSearchPathsSuite",
            "renderers": ["desktop-opengl"],
            "model_search_paths": ["third_party/models"],
            "tests": [
                {
                    "name": "Test1",
                    "gltf_test": {"rendering": {}}
                }
            ]
        }
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(data)

    def test_render_test_case_polymorphism(self):
        renderer = renderers.DesktopRenderer("desktop", "opengl", "/bin/gltf_viewer")

        gltf_case = renderers.GltfRenderTestCase(
            test_name="PointLights",
            backend="opengl",
            output_dir="/tmp/out",
            model="lucy",
            model_path="/tmp/lucy.glb",
            test_json_path="/tmp/test.json"
        )
        self.assertEqual(gltf_case.target_name, "lucy")
        self.assertEqual(gltf_case.get_out_name(renderer), "PointLights.desktop-opengl.lucy")
        self.assertEqual(gltf_case.get_out_tif_name(renderer), "/tmp/out/PointLights.desktop-opengl.lucy.tif")
        self.assertEqual(gltf_case.get_working_dir(renderer), "/tmp/renderdiff/desktop-opengl/PointLights/lucy")

        sample_case = renderers.SampleRenderTestCase(
            test_name="HelloPBR",
            backend="vulkan",
            output_dir="/tmp/out",
            target="hellopbr_1024",
            executable="hellopbr",
            warmup_frames=15,
            fixed_timestep=0.033,
            extra_args=["--window-size", "1024x1024"]
        )
        self.assertEqual(sample_case.target_name, "hellopbr_1024")
        self.assertEqual(sample_case.get_out_name(renderer), "HelloPBR.desktop-vulkan.hellopbr_1024")
        self.assertEqual(sample_case.get_out_tif_name(renderer), "/tmp/out/HelloPBR.desktop-vulkan.hellopbr_1024.tif")
        self.assertEqual(sample_case.get_working_dir(renderer), "/tmp/renderdiff/desktop-vulkan/HelloPBR/hellopbr_1024")

    def test_desktop_renderer_create_test_cases(self):
        renderer = renderers.DesktopRenderer("desktop", "opengl", "/bin/gltf_viewer")
        data = {
            "name": "PolySuite",
            "renderers": ["desktop-opengl"],
            "tests": [
                {
                    "name": "GltfTest",
                    "gltf_test": {
                        "models": ["Box"],
                        "rendering": {}
                    }
                },
                {
                    "name": "SampleTest",
                    "sample_test": {
                        "executable": "hellotriangle",
                        "args": ["--headless"]
                    }
                }
            ]
        }
        cfg = test_config.RenderTestConfig(data)
        cfg.tests[0].gltf_test.models_map = {"Box": "/models/Box.glb"}
        with tempfile.TemporaryDirectory() as tmpdir:
            gltf_cases = renderer._create_test_cases(cfg.tests[0], tmpdir)
            self.assertEqual(len(gltf_cases), 1)
            self.assertIsInstance(gltf_cases[0], renderers.GltfRenderTestCase)
            self.assertEqual(gltf_cases[0].target_name, "Box")

            sample_cases = renderer._create_test_cases(cfg.tests[1], tmpdir)
            self.assertEqual(len(sample_cases), 1)
            self.assertIsInstance(sample_cases[0], renderers.SampleRenderTestCase)
            self.assertEqual(sample_cases[0].target_name, "hellotriangle")
            self.assertEqual(sample_cases[0].extra_args, ["--headless"])

    def test_desktop_gltf_case_carries_nested_settings(self):
        renderer = renderers.DesktopRenderer("desktop", "opengl", "/bin/gltf_viewer")
        data = {
            "name": "SettingsSuite",
            "renderers": ["desktop-opengl"],
            "tests": [
                {
                    "name": "Bloom",
                    "gltf_test": {
                        "models": ["Box"],
                        "rendering": {"view.bloom.enabled": True}
                    }
                }
            ]
        }
        cfg = test_config.RenderTestConfig(data)
        cfg.tests[0].gltf_test.models_map = {"Box": "/models/Box.glb"}
        with tempfile.TemporaryDirectory() as tmpdir:
            cases = renderer._create_test_cases(cfg.tests[0], tmpdir)
        self.assertEqual(json.loads(cases[0].settings_json), {"view": {"bloom": {"enabled": True}}})

    def test_expand_dotted_keys(self):
        rendering = {
            "camera.focalLength": 35.0,
            "view.bloom.enabled": True,
            "view.dithering": "NONE",
            "animation": {"enabled": True, "time": 0.5},
            "lighting.lights": [{"type": "POINT"}],
        }
        self.assertEqual(test_config.expand_dotted_keys(rendering), {
            "camera": {"focalLength": 35.0},
            "view": {"bloom": {"enabled": True}, "dithering": "NONE"},
            "animation": {"enabled": True, "time": 0.5},
            "lighting": {"lights": [{"type": "POINT"}]},
        })

        # AutomationSpec applies keys in order and only touches the fields each one names, so a
        # later key overrides an earlier one field by field.
        self.assertEqual(
            test_config.expand_dotted_keys(
                {"animation": {"enabled": True, "time": 0.5}, "animation.time": 1.0}),
            {"animation": {"enabled": True, "time": 1.0}})

        # The expansion must not alias the test's own rendering dictionary.
        source = {"animation": {"enabled": True}}
        test_config.expand_dotted_keys(source)["animation"]["enabled"] = False
        self.assertTrue(source["animation"]["enabled"])


class TestModelVariant(unittest.TestCase):
    """Tests the choice among glTF-Sample-Assets variants of a model."""

    def setUp(self):
        self._models = tempfile.TemporaryDirectory()
        self.addCleanup(self._models.cleanup)
        root = self._models.name
        # Duck has several variants; Box has no quantized variant.
        for rel in ("Duck/glTF-Binary/Duck.glb", "Duck/glTF/Duck.gltf",
                    "Duck/glTF-Quantized/Duck.gltf", "Duck/glTF-Draco/Duck.gltf",
                    "Box/glTF-Binary/Box.glb"):
            file_path = os.path.join(root, rel)
            os.makedirs(os.path.dirname(file_path), exist_ok=True)
            open(file_path, "w").close()
        test_config._MODEL_SCAN_CACHE.clear()

    def _suite(self, preset_gltf, test_gltf):
        return {
            "name": "VariantSuite",
            "renderers": ["desktop-webgpu"],
            "presets": [{"name": "base", "gltf_test": preset_gltf}],
            "tests": [{"name": "T", "apply_presets": ["base"], "gltf_test": test_gltf}],
        }

    def _model_path(self, rel):
        return os.path.join(self._models.name, rel)

    def test_default_prefers_binary(self):
        cfg = test_config.RenderTestConfig(self._suite(
            {"model_search_paths": [self._models.name]}, {"models": ["Duck"]}))
        self.assertEqual(cfg.tests[0].gltf_test.models_map["Duck"],
                         self._model_path("Duck/glTF-Binary/Duck.glb"))

    def test_explicit_variant(self):
        cfg = test_config.RenderTestConfig(self._suite(
            {"model_search_paths": [self._models.name]},
            {"models": ["Duck"], "model_variant": "glTF-Quantized"}))
        gltf = cfg.tests[0].gltf_test
        self.assertEqual(gltf.model_variant, "glTF-Quantized")
        self.assertEqual(gltf.models_map["Duck"],
                         self._model_path("Duck/glTF-Quantized/Duck.gltf"))

    def test_variant_inherited_from_preset(self):
        cfg = test_config.RenderTestConfig(self._suite(
            {"model_search_paths": [self._models.name], "model_variant": "glTF-Draco"},
            {"models": ["Duck"]}))
        self.assertEqual(cfg.tests[0].gltf_test.models_map["Duck"],
                         self._model_path("Duck/glTF-Draco/Duck.gltf"))

    def test_missing_variant_is_reported(self):
        with self.assertRaises(AssertionError) as raised:
            test_config.RenderTestConfig(self._suite(
                {"model_search_paths": [self._models.name]},
                {"models": ["Box"], "model_variant": "glTF-Quantized"}))
        self.assertIn("glTF-Quantized", str(raised.exception))

    def test_rejects_non_variant_name(self):
        with self.assertRaises(AssertionError):
            test_config.RenderTestConfig(self._suite(
                {"model_search_paths": [self._models.name]},
                {"models": ["Duck"], "model_variant": "Quantized"}))


def _make_tiff(width: int, height: int, pixels: bytes, samples: int = 4) -> bytes:
    """Builds a minimal little-endian, uncompressed TIFF, matching what Filament writes."""
    tags = [
        (256, 4, width),           # ImageWidth
        (257, 4, height),          # ImageLength
        (259, 3, 1),               # Compression: none
        (273, 4, 0),               # StripOffsets, patched below
        (277, 3, samples),         # SamplesPerPixel
        (279, 4, len(pixels)),     # StripByteCounts
    ]
    header = struct.pack('<2sHI', b'II', 42, 8)
    ifd_size = 2 + 12 * len(tags) + 4
    strip_offset = len(header) + ifd_size
    tags = [(tag, ftype, strip_offset if tag == 273 else value) for tag, ftype, value in tags]

    ifd = struct.pack('<H', len(tags))
    for tag, ftype, value in sorted(tags):
        payload = struct.pack('<H', value) + b'\0\0' if ftype == 3 else struct.pack('<I', value)
        ifd += struct.pack('<HHI', tag, ftype, 1) + payload
    ifd += struct.pack('<I', 0)
    return header + ifd + pixels


class TestWebRenderer(unittest.TestCase):
    """Unit tests for the browser-driven renderer's naming and image acceptance rules."""

    def _renderer(self, backend='webgl'):
        # WebRenderer validates that --executable points at a real WASM bundle, so fake one.
        self._bundle = tempfile.TemporaryDirectory()
        self.addCleanup(self._bundle.cleanup)
        for name in ('gltf_viewer.html', 'gltf_viewer.js', 'gltf_viewer.wasm'):
            open(os.path.join(self._bundle.name, name), 'w').close()
        return web_renderer.WebRenderer('web', backend, self._bundle.name)

    def _renderer_with_browser(self, version):
        renderer = self._renderer()
        renderer._browser = types.SimpleNamespace(version=version)
        return renderer

    def test_accepts_the_pinned_browser(self):
        renderer = self._renderer_with_browser(web_renderer.EXPECTED_BROWSER_VERSION)
        renderer._check_browser_version()  # must not raise

    def test_rejects_an_unpinned_browser(self):
        # Without this, an unexpected browser shows up as every web golden mismatching at
        # once, with nothing pointing at the real cause.
        renderer = self._renderer_with_browser('999.0.1.2')
        with self.assertRaises(web_renderer.RasterizerMismatch) as ctx:
            renderer._check_browser_version()
        message = str(ctx.exception)
        self.assertIn('999.0.1.2', message)
        self.assertIn(web_renderer.EXPECTED_BROWSER_VERSION, message)
        # The message has to say how to fix it, not just that it is broken.
        self.assertIn('playwright install chromium', message)

    def test_browser_pin_can_be_overridden(self):
        renderer = self._renderer_with_browser('999.0.1.2')
        os.environ['RDIFF_ALLOW_ANY_BROWSER'] = '1'
        self.addCleanup(os.environ.pop, 'RDIFF_ALLOW_ANY_BROWSER', None)
        renderer._check_browser_version()  # must not raise

    def test_goldens_are_namespaced_by_platform(self):
        # Web goldens must never collide with desktop goldens: different rasterizer, different
        # pixels.
        renderer = self._renderer()
        case = web_renderer.WebGltfRenderTestCase(
            test_name="PointLights",
            backend="webgl",
            output_dir="/tmp/out",
            model="lucy",
            model_path="/tmp/lucy.glb",
            test_json_path="/tmp/test.json"
        )
        self.assertEqual(case.get_out_name(renderer), "PointLights.web-webgl.lucy")
        self.assertEqual(case.get_out_tif_name(renderer), "/tmp/out/PointLights.web-webgl.lucy.tif")
        self.assertEqual(case.get_working_dir(renderer), "/tmp/renderdiff/web-webgl/PointLights/lucy")

        renderer_webgpu = self._renderer(backend='webgpu')
        case_webgpu = web_renderer.WebGltfRenderTestCase(
            test_name="PointLights",
            backend="webgpu",
            output_dir="/tmp/out",
            model="lucy",
            model_path="/tmp/lucy.glb",
            test_json_path="/tmp/test.json"
        )
        self.assertEqual(case_webgpu.get_out_name(renderer_webgpu), "PointLights.web-webgpu.lucy")
        self.assertEqual(case_webgpu.get_out_tif_name(renderer_webgpu), "/tmp/out/PointLights.web-webgpu.lucy.tif")
        self.assertEqual(case_webgpu.get_working_dir(renderer_webgpu), "/tmp/renderdiff/web-webgpu/PointLights/lucy")

    def test_rejects_non_web_backend(self):
        with self.assertRaises(ValueError):
            self._renderer(backend='vulkan')

    def test_rejects_missing_bundle(self):
        with tempfile.TemporaryDirectory() as empty:
            with self.assertRaises(FileNotFoundError):
                web_renderer.WebRenderer('web', 'webgl', empty)

    def test_sample_tests_are_not_silently_dropped(self):
        renderer = self._renderer()
        data = {
            "name": "Suite",
            "renderers": ["web-webgl"],
            "tests": [
                {
                    "name": "SampleTest",
                    "sample_test": {"executable": "hellotriangle", "args": []}
                }
            ]
        }
        cfg = test_config.RenderTestConfig(data)
        with tempfile.TemporaryDirectory() as tmpdir:
            with self.assertRaises(NotImplementedError):
                renderer._create_test_cases(cfg.tests[0], tmpdir)

    def test_accepts_a_well_formed_render(self):
        renderer = self._renderer()
        width, height = 512, 512
        pixels = bytes((i * 7) % 251 for i in range(width * height * 4))
        self.assertIsNone(renderer._validate_tif(_make_tiff(width, height, pixels)))

    def test_accepts_any_size(self):
        # The image size follows gltf_viewer's sidebar width, which the harness does not predict.
        # A size change is caught by diffimg against the golden, not here.
        renderer = self._renderer()
        width, height = 482, 512
        pixels = bytes((i * 7) % 251 for i in range(width * height * 4))
        self.assertIsNone(renderer._validate_tif(_make_tiff(width, height, pixels)))

    def test_rejects_blank_render(self):
        # A correctly sized all-black image is the classic false pass.
        renderer = self._renderer()
        width, height = 512, 512
        problem = renderer._validate_tif(_make_tiff(width, height, bytes(width * height * 4)))
        self.assertIsNotNone(problem)
        self.assertIn('trivial', problem)

    def test_rejects_non_tiff(self):
        renderer = self._renderer()
        self.assertIsNotNone(renderer._validate_tif(b'\x89PNG\r\n\x1a\n' + bytes(64)))



class TestGoldenDeletion(unittest.TestCase):
    """Deleting goldens is destructive and hard to notice, so the scoping rules are pinned here."""

    def setUp(self):
        # The real comparator shells out to the native diffimg tool; these tests only care about
        # which files are selected, not whether their pixels differ.
        self._real_same = update_golden._same_image_diffimg
        update_golden._same_image_diffimg = lambda diffimg, a, b: True
        self.addCleanup(lambda: setattr(update_golden, '_same_image_diffimg', self._real_same))

    def _tree(self, root, names):
        for name in names:
            path = os.path.join(root, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'w') as f:
                f.write(name)

    def _deletes(self, golden_names, new_names):
        golden = tempfile.TemporaryDirectory()
        update = tempfile.TemporaryDirectory()
        self.addCleanup(golden.cleanup)
        self.addCleanup(update.cleanup)
        self._tree(golden.name, golden_names)
        self._tree(update.name, new_names)
        deletes, _ = update_golden._get_deletes_updates(update.name, golden.name, 'diffimg')
        return set(deletes)

    def test_desktop_run_does_not_delete_web_goldens(self):
        # The regression this guards: web and desktop goldens are produced by separate CI jobs,
        # so a desktop render set must not be treated as authoritative for web.
        deletes = self._deletes(
            golden_names=[
                'presubmit/Bloom.desktop-opengl.DamagedHelmet.tif',
                'presubmit/Bloom.web-webgl.DamagedHelmet.tif',
                'presubmit/Removed.desktop-opengl.DamagedHelmet.tif',
            ],
            new_names=['presubmit/Bloom.desktop-opengl.DamagedHelmet.tif'])
        self.assertEqual(deletes, {'./presubmit/Removed.desktop-opengl.DamagedHelmet.tif'})

    def test_web_run_does_not_delete_desktop_goldens(self):
        deletes = self._deletes(
            golden_names=[
                'presubmit/Bloom.desktop-opengl.DamagedHelmet.tif',
                'presubmit/Removed.web-webgl.DamagedHelmet.tif',
                'presubmit/Bloom.web-webgl.DamagedHelmet.tif',
            ],
            new_names=['presubmit/Bloom.web-webgl.DamagedHelmet.tif'])
        self.assertEqual(deletes, {'./presubmit/Removed.web-webgl.DamagedHelmet.tif'})

    def test_empty_render_set_deletes_nothing(self):
        # A render job that produced nothing (crashed, or was skipped) must not be read as
        # "every golden is stale".
        deletes = self._deletes(
            golden_names=[
                'presubmit/Bloom.desktop-opengl.DamagedHelmet.tif',
                'presubmit/Bloom.web-webgl.DamagedHelmet.tif',
            ],
            new_names=[])
        self.assertEqual(deletes, set())

    def test_unnamespaced_files_are_never_deleted(self):
        # test.json / render_results_*.json do not encode a renderer; they are refreshed by the
        # update path, never pruned.
        deletes = self._deletes(
            golden_names=['presubmit/test.json', 'presubmit/Bloom.web-webgl.X.tif'],
            new_names=['presubmit/Bloom.web-webgl.X.tif'])
        self.assertEqual(deletes, set())

    def test_aggregated_run_prunes_both_platforms(self):
        # When both legs' renders are merged before updating, stale goldens on either platform
        # are still pruned.
        deletes = self._deletes(
            golden_names=[
                'presubmit/Gone.desktop-opengl.X.tif',
                'presubmit/Gone.web-webgl.X.tif',
                'presubmit/Kept.desktop-opengl.X.tif',
                'presubmit/Kept.web-webgl.X.tif',
            ],
            new_names=[
                'presubmit/Kept.desktop-opengl.X.tif',
                'presubmit/Kept.web-webgl.X.tif',
            ])
        self.assertEqual(deletes, {'./presubmit/Gone.desktop-opengl.X.tif',
                                   './presubmit/Gone.web-webgl.X.tif'})


class TestCompareScoping(unittest.TestCase):
    """Each CI matrix leg renders one platform, so compare.py must be able to scope to it."""

    def setUp(self):
        # compare.py shells out to the native diffimg tool. These tests are about which files
        # get selected, so stand in a comparator that always reports a match.
        self._real_diffimg = compare._run_diffimg
        compare._run_diffimg = lambda *args, **kwargs: (True, {})
        self.addCleanup(lambda: setattr(compare, '_run_diffimg', self._real_diffimg))

    def _tree(self, root, names):
        for name in names:
            path = os.path.join(root, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'wb') as f:
                f.write(b'tif')

    def _compare(self, golden_names, render_names, platform=None, out_dir=None):
        golden = tempfile.TemporaryDirectory()
        render = tempfile.TemporaryDirectory()
        self.addCleanup(golden.cleanup)
        self.addCleanup(render.cleanup)
        self._tree(golden.name, golden_names)
        self._tree(render.name, render_names)
        results = compare._compare_goldens(golden.name, render.name, 'diffimg',
                                           out_dir=out_dir, platform=platform)
        return {r['name']: r['result'] for r in results}

    GOLDENS = [
        'presubmit/Bloom.desktop-opengl.Helmet.tif',
        'presubmit/Bloom.web-webgl.Helmet.tif',
    ]

    def test_scoped_run_ignores_other_platform(self):
        # The regression this guards: a desktop-only CI leg walking the whole golden tree
        # reports every web golden as missing and fails the build.
        results = self._compare(
            golden_names=self.GOLDENS,
            render_names=['presubmit/Bloom.desktop-opengl.Helmet.tif'],
            platform='desktop')
        self.assertEqual(results, {'Bloom.desktop-opengl.Helmet.tif': results_mod.RESULT_OK})

    def test_scoped_web_run_ignores_desktop(self):
        results = self._compare(
            golden_names=self.GOLDENS,
            render_names=['presubmit/Bloom.web-webgl.Helmet.tif'],
            platform='web')
        self.assertEqual(results, {'Bloom.web-webgl.Helmet.tif': results_mod.RESULT_OK})

    def test_unscoped_run_still_reports_missing(self):
        # Without --platform the old behaviour must be preserved, otherwise a genuinely
        # missing render would be silently ignored.
        results = self._compare(
            golden_names=self.GOLDENS,
            render_names=['presubmit/Bloom.desktop-opengl.Helmet.tif'])
        self.assertEqual(results.get('Bloom.web-webgl.Helmet.tif'), results_mod.RESULT_MISSING)

    def test_scoped_run_ignores_other_platform_renders(self):
        # A render with no golden is normally GOLDEN_MISSING (a build failure). Another
        # platform's render must not trigger that in a scoped run.
        results = self._compare(
            golden_names=['presubmit/Bloom.desktop-opengl.Helmet.tif'],
            render_names=[
                'presubmit/Bloom.desktop-opengl.Helmet.tif',
                'presubmit/New.web-webgl.Helmet.tif',
            ],
            platform='desktop')
        self.assertEqual(results, {'Bloom.desktop-opengl.Helmet.tif': results_mod.RESULT_OK})

    def test_scoped_run_still_reports_its_own_missing_render(self):
        # Scoping must not weaken detection within the platform being compared.
        results = self._compare(
            golden_names=self.GOLDENS,
            render_names=[],
            platform='web')
        self.assertEqual(results, {'Bloom.web-webgl.Helmet.tif': results_mod.RESULT_MISSING})

    def test_results_filename_is_namespaced_only_when_scoped(self):
        # Matrix legs upload into a shared artifact tree; an unqualified filename would have
        # one leg overwrite the other's results.
        for platform, expected in (('web', 'compare_results_web.json'),
                                   (None, 'compare_results.json')):
            out = tempfile.TemporaryDirectory()
            self.addCleanup(out.cleanup)
            self._compare(golden_names=self.GOLDENS,
                          render_names=['presubmit/Bloom.web-webgl.Helmet.tif'],
                          platform=platform, out_dir=out.name)
            written = os.listdir(os.path.join(out.name, 'presubmit'))
            self.assertIn(expected, written)


class TestTestPatterns(unittest.TestCase):
    """The filter syntax shared by --test_filter and RDIFF_ACCEPT_NEW_GOLDENS=<filter>."""

    def test_parse_commas_only(self):
        self.assertEqual(utils.parse_test_patterns(' MSAA, Bloom.desktop-* ,\tSSAO,,'),
                         ['MSAA', 'Bloom.desktop-*', 'SSAO'])
        self.assertEqual(utils.parse_test_patterns(''), [])
        self.assertEqual(utils.parse_test_patterns(None), [])

    def test_whitespace_inside_a_pattern_is_rejected(self):
        # Prose must not turn into extra patterns: 'MSAA not Bloom' would also select Bloom.
        for value in ('MSAA not Bloom', 'MSAA SSAO', 'MSAA\tSSAO', 'MSAA,Bloom SSAO'):
            with self.assertRaises(utils.TestFilterError, msg=value):
                utils.parse_test_patterns(value)

    def test_filter_arg_that_names_nothing_is_an_error(self):
        # Falling back to every test would turn a filtered golden update into a full one.
        self.assertIsNone(utils.parse_test_filter_arg(None))
        self.assertEqual(utils.parse_test_filter_arg('MSAA,SSAO'), ['MSAA', 'SSAO'])
        for value in ('', ' ', ',', ' , ,'):
            with self.assertRaises(utils.TestFilterError, msg=repr(value)):
                utils.parse_test_filter_arg(value)

    def test_bare_test_name_selects_all_its_cases(self):
        self.assertTrue(utils.match_test_pattern('MSAA.desktop-vulkan.Helmet', 'MSAA'))
        self.assertTrue(utils.match_test_pattern('MSAA.web-webgl.Helmet', 'MSAA'))
        self.assertTrue(utils.match_test_pattern('MSAA.desktop-vulkan.Helmet', 'MSAA.desktop-vulkan'))

    def test_bare_test_name_is_not_a_prefix_match(self):
        # 'Skinning' must not also accept 'SkinningBuffer'.
        self.assertFalse(utils.match_test_pattern('SkinningBuffer.desktop-opengl.X', 'Skinning'))

    def test_full_glob_still_works(self):
        # The --test_filter syntax this generalizes.
        self.assertTrue(utils.match_test_pattern('MSAA.desktop-vulkan.Helmet', 'MSAA.*vulkan*.*'))
        self.assertFalse(utils.match_test_pattern('MSAA.desktop-opengl.Helmet', 'MSAA.*vulkan*.*'))
        self.assertTrue(utils.match_test_pattern('MSAA.desktop-vulkan.Helmet', '*.*.Helmet'))

    def test_case_sensitive(self):
        self.assertFalse(utils.match_test_pattern('MSAA.desktop-vulkan.Helmet', 'msaa'))

    def test_case_name_of(self):
        self.assertEqual(utils.case_name_of('./presubmit/Bloom.desktop-opengl.X.tif'),
                         'Bloom.desktop-opengl.X')


_SRC_DIR = os.path.dirname(os.path.abspath(__file__))


def _python_accept(message):
    """Runs commit_msg.py's parser on a commit message that starts with its title."""
    _, _, description = commit_msg._parse_commit('commit 0\nAuthor: a\nDate: d\n\n' + message)
    try:
        accept, test_filter = commit_msg.parse_accept_new_goldens(description)
    except commit_msg.CommitMessageError:
        return {'accept': False, 'filter': None, 'error': True}
    return {'accept': accept, 'filter': test_filter, 'error': False}


class TestCommitMessage(unittest.TestCase):
    """RDIFF_ACCEPT_NEW_GOLDENS decides which goldens CI may overwrite, so its parsing is pinned."""

    def _accept(self, *lines):
        return commit_msg.parse_accept_new_goldens(list(lines))

    def test_no_tag(self):
        self.assertEqual(self._accept('Some body', 'RDIFF_BRANCH=foo'), (False, None))

    def test_bare_tag_accepts_everything(self):
        self.assertEqual(self._accept('RDIFF_ACCEPT_NEW_GOLDENS'), (True, None))

    def test_filter(self):
        self.assertEqual(self._accept('RDIFF_ACCEPT_NEW_GOLDENS=MSAA'), (True, 'MSAA'))
        self.assertEqual(self._accept('RDIFF_ACCEPT_NEW_GOLDENS = MSAA, Bloom.desktop-*'),
                         (True, 'MSAA,Bloom.desktop-*'))

    def test_indented_example_is_not_a_tag(self):
        # The regression this guards: the commit that introduced the filter quoted an example of
        # it, indented, in its own message, and both parsers read the example as a request.
        message = ('Title\n\nThe tag now takes a filter:\n\n'
                   '  RDIFF_ACCEPT_NEW_GOLDENS=MSAA, Bloom.desktop-vulkan\n\nMore prose.\n')
        self.assertEqual(_python_accept(message), {'accept': False, 'filter': None, 'error': False})

    def test_python_parser_matches_vectors(self):
        with open(os.path.join(_SRC_DIR, 'commit_msg_vectors.json')) as f:
            vectors = json.load(f)['vectors']
        for v in vectors:
            self.assertEqual(_python_accept(v['message']), v['expect'], msg=v['name'])

    def test_presubmit_parser_matches_vectors(self):
        # check-verification in presubmit.yml reimplements the parser in JavaScript, so that
        # rendering can start without a checkout. check_tag_parser.js runs that code, taken from
        # the workflow, against the same vectors as the test above.
        import shutil
        import subprocess
        node = shutil.which('node')
        if not node:
            if os.environ.get('GITHUB_ACTIONS') == 'true':
                self.fail('node is needed to test the presubmit tag parser')
            self.skipTest('node is not installed')
        res = subprocess.run([node, os.path.join(_SRC_DIR, 'check_tag_parser.js')],
                             capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)

    def test_cli(self):
        import subprocess
        msg = ('commit abc\nAuthor: a\nDate: d\n\nTitle\n\nBody\n'
               'RDIFF_ACCEPT_NEW_GOLDENS=MSAA\n')
        script = os.path.join(_SRC_DIR, 'commit_msg.py')

        def run(m):
            res = subprocess.run([sys.executable, script, '--mode=accept_new_goldens'],
                                 input=m, capture_output=True, text=True)
            return res.returncode, res.stdout.strip()

        self.assertEqual(run(msg), (0, 'MSAA'))
        self.assertEqual(run(msg.replace('=MSAA', '')), (0, ''))
        self.assertEqual(run(msg.replace('=MSAA', '=$(x)'))[0], 2)
        self.assertEqual(run(msg.replace('=MSAA', '=MSAA not Bloom'))[0], 2)
        self.assertEqual(run(msg.replace('RDIFF_ACCEPT_NEW_GOLDENS=MSAA', ''))[0], 1)
        self.assertEqual(run(msg.replace('RDIFF_ACCEPT', '    RDIFF_ACCEPT'))[0], 1)


def _write_tree(root, names, content=b'tif'):
    for name in names:
        path = os.path.join(root, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(content)


class TestCompareAccept(unittest.TestCase):
    """RDIFF_ACCEPT_NEW_GOLDENS=<filter> excuses exactly the selected cases in presubmit."""

    def setUp(self):
        # By default every image "differs" from its golden, so each case shows up as a failure
        # unless accepted. A test can replace self.diff to return something else.
        self.diff = lambda ref, cand: (False, {})
        self._real_diffimg = compare._run_diffimg
        compare._run_diffimg = lambda diffimg, ref, cand, *args, **kwargs: self.diff(ref, cand)
        self.addCleanup(lambda: setattr(compare, '_run_diffimg', self._real_diffimg))

    def _compare(self, golden_names, render_names, accept_filter, platform=None, test_filter=None):
        golden = tempfile.TemporaryDirectory()
        render = tempfile.TemporaryDirectory()
        self.addCleanup(golden.cleanup)
        self.addCleanup(render.cleanup)
        _write_tree(golden.name, golden_names)
        _write_tree(render.name, render_names)
        results = compare._compare_goldens(golden.name, render.name, 'diffimg',
                                           platform=platform, accept_filter=accept_filter,
                                           test_filter=test_filter)
        return {r['name']: (r['result'], bool(r.get('accepted'))) for r in results}

    def test_only_selected_cases_are_accepted(self):
        names = ['presubmit/MSAA.desktop-vulkan.H.tif', 'presubmit/MSAA.desktop-opengl.H.tif',
                 'presubmit/Bloom.desktop-vulkan.H.tif']
        results = self._compare(names, names, 'MSAA.desktop-vulkan')
        self.assertEqual(results, {
            'MSAA.desktop-vulkan.H.tif': (results_mod.RESULT_FAILED, True),
            'MSAA.desktop-opengl.H.tif': (results_mod.RESULT_FAILED, False),
            'Bloom.desktop-vulkan.H.tif': (results_mod.RESULT_FAILED, False),
        })

    def test_new_and_removed_tests_can_be_accepted(self):
        results = self._compare(
            golden_names=['presubmit/Removed.desktop-opengl.H.tif'],
            render_names=['presubmit/Added.desktop-opengl.H.tif'],
            accept_filter='Removed,Added')
        self.assertEqual(results, {
            'Removed.desktop-opengl.H.tif': (results_mod.RESULT_MISSING, True),
            'Added.desktop-opengl.H.tif': (results_mod.GOLDEN_MISSING, True),
        })

    def test_no_filter_accepts_nothing(self):
        names = ['presubmit/MSAA.desktop-vulkan.H.tif']
        self.assertEqual(self._compare(names, names, None),
                         {'MSAA.desktop-vulkan.H.tif': (results_mod.RESULT_FAILED, False)})

    def test_matching_case_that_passes_is_not_flagged(self):
        self.diff = lambda ref, cand: (True, {})
        names = ['presubmit/MSAA.desktop-vulkan.H.tif']
        self.assertEqual(self._compare(names, names, 'MSAA'),
                         {'MSAA.desktop-vulkan.H.tif': (results_mod.RESULT_OK, False)})

    def test_diffimg_error_is_never_accepted(self):
        # diffimg could not compare the images at all, so there is no difference to accept.
        self.diff = lambda ref, cand: (False, {'error': 'Invalid JSON output from diffimg'})
        names = ['presubmit/MSAA.desktop-vulkan.H.tif']
        self.assertEqual(self._compare(names, names, 'MSAA'),
                         {'MSAA.desktop-vulkan.H.tif': (results_mod.RESULT_FAILED, False)})

    def test_multi_pattern_test_filter(self):
        names = ['presubmit/MSAA.desktop-vulkan.H.tif', 'presubmit/Bloom.desktop-opengl.H.tif',
                 'presubmit/SSAO.desktop-opengl.H.tif']
        results = self._compare(names, names, None, test_filter='MSAA, Bloom.desktop-opengl')
        self.assertEqual(set(results), {'MSAA.desktop-vulkan.H.tif', 'Bloom.desktop-opengl.H.tif'})

    def test_filter_that_names_nothing_is_an_error(self):
        names = ['presubmit/MSAA.desktop-vulkan.H.tif']
        with self.assertRaises(utils.TestFilterError):
            self._compare(names, names, ' , ')
        with self.assertRaises(utils.TestFilterError):
            self._compare(names, names, None, test_filter='')

    def test_unused_patterns(self):
        results = [{'name': 'MSAA.desktop-vulkan.H.tif'}]
        self.assertEqual(compare._unused_accept_patterns(results, ['MSAA', 'Typo']), ['Typo'])

    def test_pattern_for_the_other_platform_is_not_unused(self):
        # A web leg compares no desktop case, but a desktop pattern is not a typo.
        results = [{'name': 'MSAA.web-webgl.H.tif'}]
        config_names = ['MSAA.web-webgl.H', 'Bloom.desktop-vulkan.H']
        self.assertEqual(compare._unused_accept_patterns(
            results, ['Bloom.desktop-vulkan', 'Typo'], config_names), ['Typo'])


# A stand-in for the native diffimg tool, printing the JSON of tools/diffimg/README.md: an image
# whose contents are 'same' matches its golden, 'garbage' cannot be read, and anything else differs.
_FAKE_DIFFIMG = """#!/usr/bin/env python3
import json, sys
with open(sys.argv[2], 'rb') as f:
    data = f.read()
if data == b'garbage':
    sys.exit(3)
same = data == b'same'
print(json.dumps({'passed': same, 'failingPixelCount': 0 if same else 7,
                  'maxDiffFound': [0.0] * 4 if same else [0.5, 0.0, 0.0, 0.0]}))
"""

# Sample tests resolve no model, so a suite of them parses without the glTF assets.
_SAMPLE_SUITE = {
    'name': 'presubmit',
    'renderers': ['desktop-opengl', 'web-webgl'],
    'tests': [
        {'name': 'MSAA', 'sample_test': {'executable': 'msaa'}},
        {'name': 'Bloom', 'renderers': ['desktop-opengl'], 'sample_test': {'executable': 'bloom'}},
    ],
}


class TestCompareCli(unittest.TestCase):
    """compare.py's exit code is the presubmit result, and its report is what the reviewer reads."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        root = self.tmp.name
        self.diffimg = os.path.join(root, 'diffimg')
        with open(self.diffimg, 'w') as f:
            f.write(_FAKE_DIFFIMG)
        os.chmod(self.diffimg, 0o755)
        self.config = os.path.join(root, 'suite.json')
        with open(self.config, 'w') as f:
            json.dump(_SAMPLE_SUITE, f)
        self.summary = os.path.join(root, 'summary.md')

    def _run(self, renders, *args):
        """renders maps a case name to the contents of its render; every case has a golden."""
        import subprocess
        golden = os.path.join(self.tmp.name, 'golden')
        render = os.path.join(self.tmp.name, 'render')
        for name, content in renders.items():
            _write_tree(golden, [f'presubmit/{name}.tif'], b'golden')
            _write_tree(render, [f'presubmit/{name}.tif'], content)
        env = dict(os.environ, GITHUB_ACTIONS='true', GITHUB_STEP_SUMMARY=self.summary)
        res = subprocess.run(
            [sys.executable, os.path.join(_SRC_DIR, 'compare.py'), f'--src={golden}',
             f'--dest={render}', f'--out={os.path.join(self.tmp.name, "out")}',
             f'--diffimg={self.diffimg}', '--platform=desktop', f'--test={self.config}'] +
            list(args), capture_output=True, text=True, env=env)
        summary = ''
        if os.path.exists(self.summary):
            with open(self.summary) as f:
                summary = f.read()
        return res.returncode, res.stdout, summary

    def test_accepted_differences_pass(self):
        code, out, summary = self._run(
            {'MSAA.desktop-opengl.msaa': b'new', 'Bloom.desktop-opengl.bloom': b'same'},
            '--accept_filter=MSAA')
        self.assertEqual(code, 0, msg=out)
        self.assertIn('::warning title=renderdiff (accepted): MSAA.desktop-opengl.msaa.tif::', out)
        self.assertNotIn('::error', out)
        self.assertIn('### Accepted (1)', summary)
        self.assertIn('| `MSAA.desktop-opengl.msaa.tif` | failed | [0.5, 0.0, 0.0, 0.0] | 7 |',
                      summary)

    def test_other_differences_still_fail(self):
        code, out, summary = self._run(
            {'MSAA.desktop-opengl.msaa': b'new', 'Bloom.desktop-opengl.bloom': b'new'},
            '--accept_filter=MSAA')
        self.assertEqual(code, 1, msg=out)
        self.assertIn('::error title=renderdiff: Bloom.desktop-opengl.bloom.tif::failed', out)
        self.assertIn('### Accepted (1)', summary)

    def test_unreadable_image_fails_even_when_selected(self):
        code, out, _ = self._run({'MSAA.desktop-opengl.msaa': b'garbage'}, '--accept_filter=MSAA')
        self.assertEqual(code, 1, msg=out)
        self.assertIn('::error title=renderdiff: MSAA.desktop-opengl.msaa.tif::', out)

    def test_no_filter_fails_on_any_difference(self):
        code, out, _ = self._run({'MSAA.desktop-opengl.msaa': b'new'})
        self.assertEqual(code, 1, msg=out)

    def test_unused_pattern_warning(self):
        # MSAA.web-webgl matches no compared case on this desktop run, but it is a case of the
        # suite; only the typo is reported.
        code, out, summary = self._run({'MSAA.desktop-opengl.msaa': b'same'},
                                       '--accept_filter=MSAA.web-webgl, Typo')
        self.assertEqual(code, 0, msg=out)
        self.assertIn("pattern 'Typo' matched no", out)
        self.assertNotIn("pattern 'MSAA.web-webgl'", out)
        self.assertIn('`Typo`', summary)

    def test_filter_that_names_nothing_is_an_error(self):
        code, _, _ = self._run({'MSAA.desktop-opengl.msaa': b'new'}, '--accept_filter= , ')
        self.assertEqual(code, 2)
        code, _, _ = self._run({'MSAA.desktop-opengl.msaa': b'new'}, '--test_filter=')
        self.assertEqual(code, 2)


class TestSuiteCaseNames(unittest.TestCase):
    """case_names() must name cases exactly as the renderers do, or filters would disagree."""

    DATA = {
        'name': 'PolySuite',
        'renderers': ['desktop-opengl', 'desktop-vulkan', 'web-webgl'],
        'tests': [
            {'name': 'GltfTest', 'gltf_test': {'models': ['Box'], 'rendering': {}}},
            {'name': 'SampleTest', 'renderers': ['desktop-opengl'],
             'sample_test': {'executable': 'hellotriangle', 'target': 'tri'}},
        ],
    }

    def _collect(self, platform, backend, test_filter=None):
        cfg = test_config.RenderTestConfig(self.DATA)
        cfg.tests[0].gltf_test.models_map = {'Box': '/models/Box.glb'}
        renderer = renderers.DesktopRenderer(platform, backend, '/bin/gltf_viewer',
                                             test_filter=test_filter)
        with tempfile.TemporaryDirectory() as tmpdir:
            return [c.get_out_name(renderer) for c in renderer._collect_test_cases(cfg, tmpdir)]

    def test_case_names_match_the_renderers(self):
        cfg = test_config.RenderTestConfig(self.DATA)
        collected = []
        for platform, backend in (('desktop', 'opengl'), ('desktop', 'vulkan'), ('web', 'webgl')):
            collected += self._collect(platform, backend)
        self.assertEqual(sorted(cfg.case_names()), sorted(collected))
        self.assertEqual(cfg.case_names('web'), ['GltfTest.web-webgl.Box'])

    def test_collect_with_multi_pattern_filter(self):
        self.assertEqual(
            sorted(self._collect('desktop', 'opengl', 'SampleTest, GltfTest.desktop-vulkan')),
            ['SampleTest.desktop-opengl.tri'])
        self.assertEqual(sorted(self._collect('desktop', 'vulkan', 'SampleTest,GltfTest')),
                         ['GltfTest.desktop-vulkan.Box'])

    def test_collect_with_filter_that_names_nothing_is_an_error(self):
        with self.assertRaises(utils.TestFilterError):
            self._collect('desktop', 'opengl', ' , ')


class TestPlanRenders(unittest.TestCase):
    """A postsubmit leg with nothing selected skips its build but must still record coverage."""

    def _run(self, platform, test_filter, backends):
        import subprocess
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        config = os.path.join(tmp.name, 'suite.json')
        with open(config, 'w') as f:
            json.dump(_SAMPLE_SUITE, f)
        out = os.path.join(tmp.name, 'renders')
        res = subprocess.run(
            [sys.executable, os.path.join(_SRC_DIR, 'plan_renders.py'), f'--test={config}',
             f'--platform={platform}', f'--test_filter={test_filter}', f'--backends={backends}',
             f'--output_dir={out}'], capture_output=True, text=True)
        written = {}
        suite_dir = os.path.join(out, 'presubmit')
        if os.path.isdir(suite_dir):
            for name in os.listdir(suite_dir):
                with open(os.path.join(suite_dir, name)) as f:
                    written[name] = json.load(f)
        return res.returncode, res.stdout.strip(), written

    def test_selected_platform_renders(self):
        self.assertEqual(self._run('web', 'MSAA', 'webgl webgpu'), (0, 'render=true', {}))

    def test_unselected_platform_records_empty_results(self):
        # Bloom runs on desktop only.
        self.assertEqual(self._run('web', 'Bloom', 'webgl webgpu'),
                         (0, 'render=false', {'render_results_web-webgl.json': [],
                                              'render_results_web-webgpu.json': []}))

    def test_filter_that_names_nothing_is_an_error(self):
        self.assertEqual(self._run('web', ' , ', 'webgl')[0], 2)


class TestFilteredGoldenUpdate(unittest.TestCase):
    """A filtered update must touch the selected goldens and nothing else."""

    def setUp(self):
        # Every image counts as changed, so every selected golden present in both trees updates.
        self._real_same = update_golden._same_image_diffimg
        update_golden._same_image_diffimg = lambda diffimg, a, b: False
        self.addCleanup(lambda: setattr(update_golden, '_same_image_diffimg', self._real_same))

    def _update(self, golden_names, new_names, test_filter, results=None, raw_results=None):
        """results maps a renderer spec to its render results, written as render.py writes them;
        raw_results maps a file name to contents written verbatim."""
        golden = tempfile.TemporaryDirectory()
        update = tempfile.TemporaryDirectory()
        self.addCleanup(golden.cleanup)
        self.addCleanup(update.cleanup)
        # Contents differ between the trees, so the json files count as changed too.
        for root, names in ((golden.name, golden_names), (update.name, new_names)):
            for name in names:
                _write_tree(root, [name], f'{root}:{name}'.encode())
        for spec, entries in (results or {}).items():
            _write_tree(update.name, [f'presubmit/render_results_{spec}.json'],
                        json.dumps(entries).encode())
        for name, content in (raw_results or {}).items():
            _write_tree(update.name, [f'presubmit/{name}'], content.encode())
        deletes, updates = update_golden._get_deletes_updates(
            update.name, golden.name, 'diffimg', test_filter=test_filter)
        return set(deletes), set(updates)

    @staticmethod
    def _ok(*names):
        return [{'name': n, 'result': results_mod.RESULT_OK, 'result_code': 0} for n in names]

    @staticmethod
    def _failed(*names):
        return [{'name': n, 'result': results_mod.RESULT_FAILED, 'result_code': -6} for n in names]

    GOLDENS = [
        'presubmit/test.json',
        'presubmit/render_results_desktop-opengl.json',
        'presubmit/MSAA.desktop-opengl.H.tif',
        'presubmit/MSAA.desktop-opengl.H.json',
        'presubmit/Bloom.desktop-opengl.H.tif',
        'presubmit/Bloom.web-webgl.H.tif',
    ]

    def test_filtered_render_set_leaves_everything_else(self):
        # The postsubmit render for RDIFF_ACCEPT_NEW_GOLDENS=MSAA covers only MSAA. Without the
        # filter, every other desktop-opengl golden would look stale and be deleted.
        new = [
            'presubmit/test.json',
            'presubmit/MSAA.desktop-opengl.H.tif',
            'presubmit/MSAA.desktop-opengl.H.json',
        ]
        results = {'desktop-opengl': self._ok('MSAA.desktop-opengl.H')}
        deletes, updates = self._update(self.GOLDENS, new, 'MSAA', results=results)
        self.assertEqual(deletes, set())
        self.assertEqual(updates, {'./presubmit/MSAA.desktop-opengl.H.tif',
                                   './presubmit/MSAA.desktop-opengl.H.json'})

    def test_removed_test_is_pruned_even_with_nothing_rendered(self):
        # The change removed Bloom and accepted its goldens. The filtered render produced no image
        # at all, but the renderers ran, which render_results_*.json records.
        deletes, updates = self._update(self.GOLDENS, [], 'Bloom',
                                        results={'desktop-opengl': [], 'web-webgl': []})
        self.assertEqual(deletes, {'./presubmit/Bloom.desktop-opengl.H.tif',
                                   './presubmit/Bloom.web-webgl.H.tif'})
        self.assertEqual(updates, set())

    def test_removed_test_is_kept_on_a_renderer_that_did_not_run(self):
        deletes, _ = self._update(self.GOLDENS, [], 'Bloom', results={'desktop-opengl': []})
        self.assertEqual(deletes, {'./presubmit/Bloom.desktop-opengl.H.tif'})

    def test_unreadable_render_results_do_not_count_as_coverage(self):
        deletes, _ = self._update(self.GOLDENS, [], 'Bloom', results={'desktop-opengl': []},
                                  raw_results={'render_results_web-webgl.json': 'not json',
                                               'render_results_web-webgpu.json': '{"a": 1}'})
        self.assertEqual(deletes, {'./presubmit/Bloom.desktop-opengl.H.tif'})

    def test_crashed_selected_case_keeps_its_golden(self):
        deletes, updates = self._update(
            self.GOLDENS, [], 'Bloom',
            results={'desktop-opengl': self._failed('Bloom.desktop-opengl.H')})
        self.assertEqual((deletes, updates), (set(), set()))

    def test_crashed_case_keeps_its_golden_without_a_filter(self):
        # MSAA rendered on desktop-opengl, which makes that renderer count as covered; Bloom
        # crashed there and must not be read as removed.
        new = ['presubmit/MSAA.desktop-opengl.H.tif', 'presubmit/MSAA.desktop-opengl.H.json']
        results = {'desktop-opengl': self._ok('MSAA.desktop-opengl.H') +
                                     self._failed('Bloom.desktop-opengl.H')}
        deletes, _ = self._update(self.GOLDENS, new, None, results=results)
        self.assertNotIn('./presubmit/Bloom.desktop-opengl.H.tif', deletes)

    def test_new_test_is_added(self):
        new = ['presubmit/Added.desktop-opengl.H.tif']
        results = {'desktop-opengl': self._ok('Added.desktop-opengl.H')}
        deletes, updates = self._update(self.GOLDENS, new, 'Added', results=results)
        self.assertEqual((deletes, updates), (set(), {'./presubmit/Added.desktop-opengl.H.tif'}))

    def test_filter_that_names_nothing_is_an_error(self):
        # Rather than a full update, which on a partial render set deletes what it left out.
        with self.assertRaises(utils.TestFilterError):
            self._update(self.GOLDENS, [], ' , ', results={'desktop-opengl': []})


class TestMergeToMain(unittest.TestCase):

    def test_missing_branch_stops_before_touching_main(self):
        import golden_manager
        manager = golden_manager.GoldenManager.__new__(golden_manager.GoldenManager)
        manager.working_dir_ = tempfile.gettempdir()
        manager.access_token_ = 'token'
        manager.access_type_ = golden_manager.ACCESS_TYPE_TOKEN
        manager.branch_ = None
        calls = []
        manager.update = lambda: None

        def git(cmd, capture_output=False, raise_errors=False):
            calls.append(cmd)
            return (1, '') if cmd.startswith('checkout') else (0, '')

        manager._git_exec = git
        with self.assertRaises(RuntimeError):
            manager.merge_to_main('accept-goldens-12345678', 'abc', push_to_remote=True)
        self.assertEqual(calls, ['checkout accept-goldens-12345678'])


def validate_config_file(file_path: str) -> bool:
    """Parses and validates a given JSON test configuration file."""

    if not os.path.exists(file_path):
        print(f"[FAIL] Configuration file does not exist: {file_path}", file=sys.stderr)
        return False

    try:
        cfg = test_config.parse_from_path(file_path)
        gltf_count = sum(1 for t in cfg.tests if t.is_gltf_test)
        sample_count = sum(1 for t in cfg.tests if t.is_sample_test)
        print(
            f"[PASS] {file_path}: suite='{cfg.name}', "
            f"renderers={cfg.renderers}, presets={len(cfg.presets)}, "
            f"total_tests={len(cfg.tests)} (gltf={gltf_count}, sample={sample_count})"
        )
        return True
    except Exception as e:
        print(f"[FAIL] Failed to parse {file_path}: {e}", file=sys.stderr)
        return False


def main():
    import argparse

    parser = argparse.ArgumentParser(description="Validate RenderDiff test configurations and schema invariants.")
    parser.add_argument("configs", nargs="*", help="Paths to configuration JSON files to validate.")
    args = parser.parse_args()

    print("=== Running Schema Invariant Unit Tests ===")
    loader = unittest.TestLoader()
    suite = unittest.TestSuite(
        loader.loadTestsFromTestCase(cls)
        for cls in (TestSchemaInvariants, TestModelVariant, TestWebRenderer,
                    TestGoldenDeletion, TestCompareScoping, TestTestPatterns,
                    TestCommitMessage, TestCompareAccept, TestCompareCli, TestSuiteCaseNames,
                    TestPlanRenders, TestFilteredGoldenUpdate, TestMergeToMain))

    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    if not result.wasSuccessful():
        print("[FAIL] Schema invariant tests failed!", file=sys.stderr)
        sys.exit(1)

    if args.configs:
        print("\n=== Validating Specified Configuration Files ===")
        all_passed = True
        for config_path in args.configs:
            if not validate_config_file(config_path):
                all_passed = False

        if not all_passed:
            print("\n[FAIL] One or more configuration files failed schema validation!", file=sys.stderr)
            sys.exit(1)
        print("\n[SUCCESS] All specified configuration files are valid!")
    else:
        print("\nNotice: No configuration files passed via CLI arguments to validate.")

    sys.exit(0)


if __name__ == "__main__":
    main()
