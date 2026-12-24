# Copyright (C) 2024 The Android Open Source Project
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

from utils import execute, ArgParseImpl

import copy
import glob
from itertools import chain
import json
import sys
import os
from os import path
from typing import Optional

def _is_list_of_strings(field):
  return isinstance(field, list) and all(isinstance(item, str) for item in field)

def _is_string(s):
  return isinstance(s, str)

def _is_dict(s):
  return isinstance(s, dict)

def validate_tolerance(tolerance):
  """
  Validate tolerance configuration structure.

  Tolerance follows the imagediff/diffimg schema:
  {
    "mode": "LEAF" | "AND" | "OR",
    "maxAbsDiff": float,           // For LEAF mode
    "maxFailingPixelsFraction": float, // Global check
    "children": [...]              // For AND/OR mode
  }
  """
  valid_keys = {'mode', 'maxAbsDiff', 'maxFailingPixelsFraction', 'children', 'swizzle', 'channelMask', 'shiftRadius', 'blurRadius'}
  tolerance_keys = set(tolerance.keys())
  invalid_keys = tolerance_keys - valid_keys
  assert len(invalid_keys) == 0, f"Invalid tolerance keys: {invalid_keys}"

  if 'children' in tolerance:
    mode = tolerance.get('mode', 'AND')
    assert mode in ['AND', 'OR'], f"Invalid mode for node with children: {mode}"

    children = tolerance['children']
    assert isinstance(children, list), "children must be a list"
    assert len(children) > 0, "children list cannot be empty"

    for child in children:
      validate_tolerance(child)
  else:
    if 'maxAbsDiff' in tolerance:
      assert isinstance(tolerance['maxAbsDiff'], (int, float)), "maxAbsDiff must be numeric"
      assert tolerance['maxAbsDiff'] >= 0, "maxAbsDiff must be non-negative"

    if 'maxFailingPixelsFraction' in tolerance:
      assert isinstance(tolerance['maxFailingPixelsFraction'], (int, float)), "maxFailingPixelsFraction must be numeric"
      assert 0 <= tolerance['maxFailingPixelsFraction'] <= 1.0, "maxFailingPixelsFraction must be 0.0-1.0"


def _deep_merge(dest, src):
  """Merges src into dest. Nested objects merge key by key, and anything else is replaced."""
  for key, value in src.items():
    if _is_dict(value) and _is_dict(dest.get(key)):
      _deep_merge(dest[key], value)
    else:
      dest[key] = copy.deepcopy(value)


def expand_dotted_keys(rendering):
  """
  Expands AutomationSpec-style keys such as "view.bloom.enabled" into nested objects.

  This is the form gltf_viewer's --settings reads. AutomationSpec applies each key as
  {"view": {"bloom": {"enabled": ...}}} on top of the previous ones, and the Settings parser only
  touches the fields it is given, so later keys override earlier ones field by field. The merge
  below reproduces that, which keeps a test meaning the same thing under --batch and --settings.
  """
  out = {}
  for key, value in rendering.items():
    nested = value
    for part in reversed(key.split('.')):
      nested = {part: nested}
    _deep_merge(out, nested)
  return out


_MODEL_SCAN_CACHE = {}

# glTF-Sample-Assets ships several variants of a model under the same file name, e.g.
# Models/Duck/{glTF,glTF-Binary,glTF-Embedded,glTF-Draco,glTF-Quantized}/Duck.{gltf,glb}.
# By default only glTF-Binary, and failing that glTF, is accepted. The other variants encode the
# data differently (quantized, Draco, meshopt, ...) and can render differently, so silently falling
# back to one of them would make a golden depend on which variants happen to be present.
# A test that wants one of the other variants names it explicitly with gltf_test.model_variant.
_PREFERRED_VARIANT_DIRS = ('glTF-Binary', 'glTF')
_VARIANT_DIR_PREFIX = 'glTF'


def _variant_of(model_file):
  return path.basename(path.dirname(model_file))


def _select_model_file(name, files):
  """
  Picks the file to use among all files that share a model name within one search path.

  The choice must not depend on the filesystem: glob returns entries in directory order, which
  differs between runner images. Letting that order decide once swapped Duck to its
  glTF-Quantized variant and broke the WebGPU golden.
  """
  for preferred in _PREFERRED_VARIANT_DIRS:
    matches = [f for f in files if _variant_of(f) == preferred]
    if len(matches) == 1:
      return matches[0]
    if len(matches) > 1:
      break

  # A single file outside a variant layout, e.g. third_party/models/lucy/lucy.glb.
  if len(files) == 1 and not _variant_of(files[0]).startswith(_VARIANT_DIR_PREFIX):
    return files[0]

  candidates = '\n  '.join(sorted(files))
  raise ValueError(f"Cannot choose a file for model '{name}': expected exactly one file in a "
                   f"{' or '.join(_PREFERRED_VARIANT_DIRS)} directory. Candidates:\n  {candidates}")


def _select_model_variant_file(name, files, model_variant):
  """
  Picks the file of an explicitly requested variant, or None if the model does not have it.
  """
  matches = [f for f in files if _variant_of(f) == model_variant]
  if len(matches) > 1:
    candidates = '\n  '.join(sorted(matches))
    raise ValueError(f"Cannot choose a file for model '{name}': expected exactly one file in a "
                     f"{model_variant} directory. Candidates:\n  {candidates}")
  return matches[0] if matches else None


def scan_models(search_paths, base_dir=None, model_variant=None):
  """
  Recursively scan for .glb and .gltf files across search_paths.
  Results are cached by the ordered list of resolved search paths and the model variant.

  When a model name appears in several search paths, the last search path wins. Within a single
  search path, the file is chosen by _select_model_file, which raises if the choice is ambiguous.

  When model_variant is given (e.g. 'glTF-Quantized'), only files directly inside a directory of
  that name are considered, and models that do not have that variant are left out.
  """
  resolved_paths = []
  for p in search_paths:
    if not path.isabs(p):
      if path.isdir(p):
        resolved_paths.append(path.abspath(p))
      elif base_dir and path.isdir(path.join(base_dir, p)):
        resolved_paths.append(path.abspath(path.join(base_dir, p)))
      else:
        resolved_paths.append(path.abspath(p))
    else:
      resolved_paths.append(path.abspath(p))

  # Order matters, because a later search path overrides an earlier one.
  cache_key = (tuple(resolved_paths), model_variant)
  if cache_key in _MODEL_SCAN_CACHE:
    return _MODEL_SCAN_CACHE[cache_key]

  models = {}
  for d in resolved_paths:
    if not path.isdir(d):
      continue
    glb_files = glob.glob(f'{d}/**/*.glb', recursive=True)
    gltf_files = glob.glob(f'{d}/**/*.gltf', recursive=True)
    candidates = {}
    for model_file in chain(glb_files, gltf_files):
      name = path.splitext(path.basename(model_file))[0]
      candidates.setdefault(name, []).append(path.abspath(model_file))
    for name, files in candidates.items():
      if model_variant:
        selected = _select_model_variant_file(name, files, model_variant)
        if selected:
          models[name] = selected
      else:
        models[name] = _select_model_file(name, files)

  _MODEL_SCAN_CACHE[cache_key] = models
  return models


class GltfTestConfig:
  def __init__(self, data, inherited_search_paths=None, inherited_models=None, inherited_rendering=None, base_dir=None,
               inherited_model_variant=None):
    assert _is_dict(data), "gltf_test must be a dictionary"

    # 1. Resolve model search paths
    search_paths = list(inherited_search_paths or [])
    if 'model_search_paths' in data:
      test_search_paths = data['model_search_paths']
      assert _is_list_of_strings(test_search_paths), "gltf_test.model_search_paths must be a list of strings"
      for sp in test_search_paths:
        if sp not in search_paths:
          search_paths.append(sp)
    self.model_search_paths = search_paths

    # 2. Discover available models
    model_variant = data.get('model_variant', inherited_model_variant)
    if model_variant is not None:
      assert _is_string(model_variant) and model_variant.startswith(_VARIANT_DIR_PREFIX), \
        f"gltf_test.model_variant must be a glTF-Sample-Assets variant directory name such as " \
        f"'glTF-Quantized', got {model_variant!r}"
    self.model_variant = model_variant
    self.models_map = scan_models(self.model_search_paths, base_dir=base_dir,
                                  model_variant=model_variant)

    # 3. Resolve models list
    models = list(inherited_models or [])
    if 'models' in data:
      test_models = data['models']
      assert _is_list_of_strings(test_models), "gltf_test.models must be a list of strings"
      models = test_models
    self.models = models

    # Check that each model exists if search paths are provided
    if self.model_search_paths and self.models:
      variant_note = f" with variant '{model_variant}'" if model_variant else ""
      for m in self.models:
        assert m in self.models_map, \
          f"Model '{m}'{variant_note} not found in model_search_paths: {self.model_search_paths}"

    # 4. Resolve rendering automation dictionary
    rendering = dict(inherited_rendering or {})
    if 'rendering' in data:
      assert _is_dict(data['rendering']), "gltf_test.rendering must be a dictionary"
      rendering.update(data['rendering'])
    self.rendering = rendering


class SampleTestConfig:
  def __init__(self, data, inherited_warmup_frames=None, inherited_fixed_timestep=None, inherited_args=None):
    assert _is_dict(data), "sample_test must be a dictionary"

    assert 'executable' in data, "sample_test must specify 'executable'"
    assert _is_string(data['executable']), "sample_test.executable must be a string"
    self.executable = data['executable']

    self.target = data.get('target', self.executable)
    assert _is_string(self.target), "sample_test.target must be a string"

    warmup_default = inherited_warmup_frames if inherited_warmup_frames is not None else 10
    self.warmup_frames = data.get('warmup_frames', warmup_default)
    assert isinstance(self.warmup_frames, int) and self.warmup_frames >= 0, "sample_test.warmup_frames must be a non-negative integer"

    timestep_default = inherited_fixed_timestep if inherited_fixed_timestep is not None else 0.0166667
    self.fixed_timestep = float(data.get('fixed_timestep', timestep_default))

    args = list(inherited_args or [])
    if 'args' in data:
      assert _is_list_of_strings(data['args']), "sample_test.args must be a list of strings"
      args += data['args']
    self.args = args


class PresetConfig:
  def __init__(self, data, base_dir=None):
    assert 'name' in data, "Preset must have a 'name'"
    assert _is_string(data['name']), "Preset 'name' must be a string"
    self.name = data['name']

    # Parse tolerance configuration from preset
    tolerance = data.get('tolerance')
    if tolerance:
      assert _is_dict(tolerance), "tolerance must be a dictionary"
      validate_tolerance(tolerance)
      self.tolerance = tolerance
    else:
      self.tolerance = None

    self.renderers = data.get('renderers')
    if self.renderers is not None:
      assert _is_list_of_strings(self.renderers), \
        f"Preset '{self.name}' renderers must be a list of strings"

    # Strict schema: reject legacy flat fields
    assert 'rendering' not in data, f"Preset '{self.name}' defines legacy root-level 'rendering'; use 'gltf_test'"
    assert 'models' not in data, f"Preset '{self.name}' defines legacy root-level 'models'; use 'gltf_test'"
    assert 'model_search_paths' not in data, f"Preset '{self.name}' defines legacy root-level 'model_search_paths'; use 'gltf_test'"
    assert 'model_list_file' not in data, f"Preset '{self.name}' defines legacy 'model_list_file' which is no longer supported"

    assert not ('gltf_test' in data and 'sample_test' in data), \
      f"Preset '{self.name}' cannot define both 'gltf_test' and 'sample_test'"

    self.gltf_data = data.get('gltf_test')
    self.sample_data = data.get('sample_test')


class TestConfig:
  def __init__(self, data, presets, default_renderers, base_dir=None):
    assert 'name' in data, "Test must have a 'name'"
    assert _is_string(data['name']), "Test 'name' must be a string"
    self.name = data['name']

    description = data.get('description')
    if description:
      assert _is_string(description), "description must be a string"
    self.description = description

    test_renderers = data.get('renderers')
    if test_renderers is not None:
      assert _is_list_of_strings(test_renderers), f"Test '{self.name}' renderers must be a list of strings"

    self.apply_presets = data.get('apply_presets', [])
    assert _is_list_of_strings(self.apply_presets), f"Test '{self.name}' apply_presets must be a list of strings"

    # Strict schema: reject legacy flat fields
    assert 'rendering' not in data, f"Test '{self.name}' defines legacy root-level 'rendering'; use 'gltf_test'"
    assert 'models' not in data, f"Test '{self.name}' defines legacy root-level 'models'; use 'gltf_test'"
    assert 'model_search_paths' not in data, f"Test '{self.name}' defines legacy root-level 'model_search_paths'; use 'gltf_test'"
    assert 'model_list_file' not in data, f"Test '{self.name}' defines legacy 'model_list_file' which is no longer supported"

    assert ('gltf_test' in data) ^ ('sample_test' in data), \
      f"Test '{self.name}' must define exactly one of 'gltf_test' or 'sample_test'"

    self.is_gltf_test = 'gltf_test' in data
    self.is_sample_test = 'sample_test' in data

    # 1. Process presets in order
    preset_dict = {p.name: p for p in presets}
    preset_tolerance = None

    # gltf inheritance accumulators
    inherited_search_paths = []
    inherited_models = []
    inherited_model_variant = None
    inherited_rendering = {}

    # sample inheritance accumulators
    inherited_warmup_frames = None
    inherited_fixed_timestep = None
    inherited_args = []

    # Note that this needs to applied in order.  Models will be overwritten.
    # Properties will be "added" in order.
    # Tolerance and renderers are inherited from the LAST preset that defines them.
    preset_renderers = None
    for preset_name in self.apply_presets:
      assert preset_name in preset_dict, f"Used preset '{preset_name}' which is not defined in presets"
      preset = preset_dict[preset_name]

      if preset.tolerance:
        preset_tolerance = preset.tolerance

      if preset.renderers is not None:
        preset_renderers = preset.renderers

      if self.is_gltf_test:
        assert preset.sample_data is None, \
          f"Test '{self.name}' is a gltf_test but applied preset '{preset_name}' defines sample_test"
        if preset.gltf_data:
          p_gltf = preset.gltf_data
          if 'model_search_paths' in p_gltf:
            for sp in p_gltf['model_search_paths']:
              if sp not in inherited_search_paths:
                inherited_search_paths.append(sp)
          if 'models' in p_gltf:
            inherited_models = p_gltf['models']
          if 'model_variant' in p_gltf:
            inherited_model_variant = p_gltf['model_variant']
          if 'rendering' in p_gltf:
            inherited_rendering.update(p_gltf['rendering'])
      elif self.is_sample_test:
        assert preset.gltf_data is None, \
          f"Test '{self.name}' is a sample_test but applied preset '{preset_name}' defines gltf_test"
        if preset.sample_data:
          p_sample = preset.sample_data
          if 'warmup_frames' in p_sample:
            inherited_warmup_frames = p_sample['warmup_frames']
          if 'fixed_timestep' in p_sample:
            inherited_fixed_timestep = p_sample['fixed_timestep']
          if 'args' in p_sample:
            inherited_args += p_sample['args']

    # 2. Resolve tolerance (test tolerance overrides preset tolerance)
    tolerance = data.get('tolerance')
    if tolerance:
      assert _is_dict(tolerance), f"Test '{self.name}' tolerance must be a dictionary"
      validate_tolerance(tolerance)
      self.tolerance = tolerance
    else:
      self.tolerance = preset_tolerance

    # Resolve renderers (test > last preset > root default)
    if test_renderers is not None:
      self.renderers = test_renderers
    elif preset_renderers is not None:
      self.renderers = preset_renderers
    else:
      self.renderers = default_renderers

    # 3. Instantiate specific test config
    if self.is_gltf_test:
      self.gltf_test = GltfTestConfig(
        data['gltf_test'],
        inherited_search_paths=inherited_search_paths,
        inherited_models=inherited_models,
        inherited_rendering=inherited_rendering,
        base_dir=base_dir,
        inherited_model_variant=inherited_model_variant
      )
      self.sample_test = None
    else:
      self.sample_test = SampleTestConfig(
        data['sample_test'],
        inherited_warmup_frames=inherited_warmup_frames,
        inherited_fixed_timestep=inherited_fixed_timestep,
        inherited_args=inherited_args
      )
      self.gltf_test = None

  def to_filament_format(self):
    json_out = {
      'name': self.name,
      'base': self.gltf_test.rendering if self.gltf_test else {}
    }
    return json.dumps(json_out)

  def to_settings_format(self):
    """The test's rendering settings as the nested JSON read by gltf_viewer --settings."""
    return json.dumps(expand_dotted_keys(self.gltf_test.rendering if self.gltf_test else {}),
                      indent=2)


class RenderTestConfig:
  def __init__(self, data, base_dir=None):
    assert 'name' in data, "Root config must specify 'name'"
    assert _is_string(data['name']), "Root config 'name' must be a string"
    self.name = data['name']

    # Support 'renderers' (desktop) or 'backends' (android)
    renderers = data.get('renderers', data.get('backends'))
    assert renderers is not None, "Root config must specify 'renderers'"
    assert _is_list_of_strings(renderers), "Root config 'renderers' must be a list of strings"
    self.renderers = renderers

    # Strict schema: reject legacy root fields
    assert 'model_search_paths' not in data, "Root config specifies legacy 'model_search_paths'; move under presets or tests 'gltf_test'"
    assert 'model_list_file' not in data, "Root config specifies legacy 'model_list_file' which is removed"
    assert 'rendering' not in data, "Root config specifies legacy 'rendering'; move under presets or tests 'gltf_test'"

    preset_data = data.get('presets', [])
    self.presets = [
      PresetConfig(p, base_dir=base_dir)
      for p in preset_data
    ]

    assert 'tests' in data, "Root config must specify 'tests'"
    self.tests = [
      TestConfig(
        t,
        presets=self.presets,
        default_renderers=self.renderers,
        base_dir=base_dir
      )
      for t in data['tests']
    ]

    # We cannot have duplicate test names
    test_names = [t.name for t in self.tests]
    assert len(test_names) == len(set(test_names)), f"Duplicate test names detected: {test_names}"

  def case_names(self, platform=None):
    """The '{test}.{platform}-{backend}.{target}' name of every case the suite renders.

    These are the names the renderers give their output (RenderTestCase.get_out_name), worked out
    without a renderer, so that a test filter can be checked against the suite without building
    anything. With a platform, only that platform's cases are listed.
    """
    names = []
    for t in self.tests:
      targets = t.gltf_test.models if t.is_gltf_test else [t.sample_test.target]
      for spec in t.renderers:
        if platform and spec.split('-')[0] != platform:
          continue
        names += [f'{t.name}.{spec}.{target}' for target in targets]
    return names


def _remove_comments_from_json_txt(json_txt):
  res = []
  for line in json_txt.split('\n'):
    if '//' in line:
      line = line.split('//')[0]
    res.append(line)
  return '\n'.join(res)


def parse_from_path(config_path):
  with open(config_path, 'r') as f:
    json_txt = json.loads(_remove_comments_from_json_txt(f.read()))
    base_dir = path.dirname(path.abspath(config_path))
    return RenderTestConfig(json_txt, base_dir=base_dir)


def list_sample_executables_from_path(config_path):
  """Extracts sample_test executable targets from a config JSON without resolving glTF paths."""
  with open(config_path, 'r') as f:
    data = json.loads(_remove_comments_from_json_txt(f.read()))
  presets = {
    p['name']: p.get('sample_test', {}).get('executable')
    for p in data.get('presets', [])
  }
  executables = []
  seen = set()
  for t in data.get('tests', []):
    if 'sample_test' not in t:
      continue
    exe = t['sample_test'].get('executable')
    if not exe:
      for pname in t.get('apply_presets', []):
        if presets.get(pname):
          exe = presets[pname]
    if exe and exe not in seen:
      seen.add(exe)
      executables.append(exe)
  return executables


if __name__ == "__main__":
  parser = ArgParseImpl()
  parser.add_argument('--test', help='Configuration of the test', required=True)
  parser.add_argument('--list-sample-executables', action='store_true',
                      help='Print space-separated sample_test executables without resolving models')

  args, _ = parser.parse_known_args(sys.argv[1:])
  if args.list_sample_executables:
    print(' '.join(list_sample_executables_from_path(args.test)))
  else:
    test = parse_from_path(args.test)
