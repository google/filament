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

"""Decides whether a filtered render of one platform has anything to render.

The postsubmit job that renders the goldens for RDIFF_ACCEPT_NEW_GOLDENS=<filter> runs one leg per
platform, and a filter often names cases of one platform only. Building and rendering the other
platform would then take a paid runner for most of an hour to produce no image, so the leg asks
this script first:

  python3 plan_renders.py --test=<suite.json> --platform=web --test_filter=<filter> \\
      --backends="webgl webgpu" --output_dir=out/renderdiff/renders

It prints 'render=true' when the filter selects a case of the platform, for $GITHUB_OUTPUT. When it
selects none it prints 'render=false', and writes an empty render_results_<platform>-<backend>.json
for each backend into the suite's output directory, exactly as render.py does for a backend with no
case to render. update_golden.py reads those files to tell that the platform was covered, which is
what lets it prune the goldens of a test the change removed.
"""

import json
import os
import sys

import test_config
from utils import ArgParseImpl, mkdir_p, matches_test_patterns, parse_test_filter_arg
from utils import TestFilterError


def plan(cfg, platform, patterns):
  """The case names of the platform that the patterns select."""
  return [n for n in cfg.case_names(platform) if matches_test_patterns(n, patterns)]


def write_empty_results(cfg, platform, backends, output_dir):
  named_output_dir = os.path.join(output_dir, cfg.name)
  mkdir_p(named_output_dir)
  written = []
  for backend in backends:
    path = os.path.join(named_output_dir, f'render_results_{platform}-{backend}.json')
    with open(path, 'w') as f:
      json.dump([], f)
    written.append(path)
  return written


if __name__ == '__main__':
  parser = ArgParseImpl()
  parser.add_argument('--test', help='Test suite configuration', required=True)
  parser.add_argument('--platform', help='Platform of this leg (desktop or web)', required=True)
  parser.add_argument('--test_filter', help='The filter of RDIFF_ACCEPT_NEW_GOLDENS', required=True)
  parser.add_argument('--backends', required=True,
                      help='The backends generate.sh renders for the platform, separated by spaces')
  parser.add_argument('--output_dir', help='Where the renders go', required=True)
  args, _ = parser.parse_known_args(sys.argv[1:])

  try:
    patterns = parse_test_filter_arg(args.test_filter)
  except TestFilterError as e:
    print(f'Error: {e}', file=sys.stderr)
    sys.exit(2)

  cfg = test_config.parse_from_path(args.test)
  selected = plan(cfg, args.platform, patterns)
  if selected:
    print(f'{len(selected)} {args.platform} case(s) selected:\n  ' + '\n  '.join(selected),
          file=sys.stderr)
    print('render=true')
  else:
    written = write_empty_results(cfg, args.platform, args.backends.split(), args.output_dir)
    print(f'The filter selects no {args.platform} case; skipping the build and the render. '
          f'Wrote:\n  ' + '\n  '.join(written), file=sys.stderr)
    print('render=false')
