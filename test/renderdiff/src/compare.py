import concurrent.futures
import glob
import os
import sys
import pprint
import json
import subprocess
import tempfile

from utils import execute, ArgParseImpl, important_print, mkdir_p, renderer_platform
from utils import parse_test_filter_arg, matches_test_patterns, match_test_pattern, case_name_of
from utils import TestFilterError
from results import RESULT_OK, RESULT_FAILED, RESULT_MISSING, GOLDEN_MISSING
import test_config

def _get_tolerance_for_test_case(test_case_name, test_config_obj):
  if not test_config_obj:
    return None

  # Extract test name from test case (remove backend and model)
  # Format: TestName.backend.model -> TestName
  test_name = test_case_name.split('.')[0]

  for test in test_config_obj.tests:
    if test.name == test_name:
      return test.tolerance

  return None

def _run_diffimg(diffimg_path, ref_path, cand_path, tolerance=None, diff_out_path=None):
  cmd = [diffimg_path, ref_path, cand_path]

  config_file = None
  if tolerance:
    fd, config_file = tempfile.mkstemp(suffix='.json', text=True)
    with os.fdopen(fd, 'w') as f:
      json.dump(tolerance, f)
    cmd.extend(['--config', config_file])

  if diff_out_path:
    cmd.extend(['--diff', diff_out_path])

  try:
    result_proc = subprocess.run(cmd, capture_output=True, text=True)
    # diffimg outputs JSON to stdout even on failure (exit code might be non-zero for mismatch)
    # However, if it crashed or failed to run, stdout might be empty or not JSON.

    output = result_proc.stdout.strip()
    if not output:
      return False, {'error': 'No output from diffimg', 'stderr': result_proc.stderr}

    try:
      result_json = json.loads(output)
      passed = result_json.get('passed', False)
      return passed, result_json
    except json.JSONDecodeError:
      return False, {'error': 'Invalid JSON output from diffimg', 'stdout': output, 'stderr': result_proc.stderr}

  except Exception as e:
    return False, {'error': f'Failed to run diffimg: {e}'}
  finally:
    if config_file and os.path.exists(config_file):
      os.remove(config_file)


def _mark_accepted(results, accept_patterns):
  """Flags the failures that the change has declared to be expected.

  A failure whose test case matches one of the accept patterns (from RDIFF_ACCEPT_NEW_GOLDENS=...)
  keeps its result, so that the viewer and the artifact still show what changed, and gains
  'accepted': True, which keeps it from failing the run. Cases that match but did not fail are
  left alone.

  A result with an 'error' is never accepted: diffimg could not compare the images at all (an
  unreadable TIFF, say), so there is no difference to accept, and postsubmit would fail on the
  same image rather than update its golden.

  This is not the exact set of goldens postsubmit replaces. Postsubmit renders every selected case
  and replaces each one whose image differs from its golden at all, or whose settings JSON differs
  as text, without the per-test tolerance applied here. A selected case that passed within its
  tolerance, or changed only its settings, is replaced as well.
  """
  if not accept_patterns:
    return
  for r in results:
    if r['result'] == RESULT_OK or 'error' in r:
      continue
    if matches_test_patterns(case_name_of(r['name']), accept_patterns):
      r['accepted'] = True

def _compare_goldens(base_dir, comparison_dir, diffimg_path, out_dir=None, test_filter=None,
                     test_config_path=None, platform=None, accept_filter=None):
  # A filter that was given but names nothing raises TestFilterError rather than selecting every
  # test (see parse_test_filter_arg).
  filter_patterns = parse_test_filter_arg(test_filter, '--test_filter') or []
  accept_patterns = parse_test_filter_arg(accept_filter, '--accept_filter') or []

  golden_files = glob.glob(os.path.join(base_dir, "./**/*.tif"), recursive=True)
  comp_files = glob.glob(os.path.join(comparison_dir, "./**/*.tif"), recursive=True)

  if filter_patterns:
    golden_files = [f for f in golden_files if matches_test_patterns(case_name_of(f), filter_patterns)]
    comp_files = [f for f in comp_files if matches_test_patterns(case_name_of(f), filter_patterns)]

  # A single CI job only renders one platform (desktop renders the native gltf_viewer against
  # Mesa, web renders the wasm build in a headless browser; each is its own matrix leg), so
  # without this filter the desktop job would walk the whole golden tree and report every 'web-*'
  # golden as RESULT_MISSING purely because it never tried to render one. Scoping by platform
  # lets each matrix leg compare exactly what it produced.
  if platform:
    golden_files = [f for f in golden_files if renderer_platform(f) == platform]
    comp_files = [f for f in comp_files if renderer_platform(f) == platform]

  all_files = [os.path.abspath(f) for f in golden_files]
  test_dirs = set(
      [os.path.relpath(os.path.dirname(f), base_dir) for f in golden_files] +
      [os.path.relpath(os.path.dirname(f), comparison_dir) for f in comp_files]
  )
  all_results = []

  # Parse test configuration if provided
  test_config_obj = None
  if test_config_path and os.path.exists(test_config_path):
    try:
      test_config_obj = test_config.parse_from_path(test_config_path)
    except Exception as e:
      important_print(f"Warning: Could not parse test config {test_config_path}: {e}")

  def single_test(src_dir, dest_dir, src_fname):
    src_fname = os.path.abspath(src_fname)
    test_case = src_fname.replace(f'{src_dir}/', '')
    dest_fname = os.path.join(dest_dir, test_case)
    result = {
      'name': test_case,
    }

    if not os.path.exists(dest_fname):
      result['result'] = RESULT_MISSING
    else:
      # Get tolerance configuration for this test case
      tolerance = _get_tolerance_for_test_case(test_case.replace('.tif', ''), test_config_obj)

      diff_fname = None
      if output_test_dir:
        diff_fname = os.path.join(output_test_dir, f"{test_case.replace('.tif', '_diff.tif')}")
        # Ensure subdirectories exist for diff output
        os.makedirs(os.path.dirname(diff_fname), exist_ok=True)

      # Compare images using diffimg
      comparison_result, stats = _run_diffimg(diffimg_path, src_fname, dest_fname, tolerance, diff_fname)

      if not comparison_result:
        result['result'] = RESULT_FAILED
        if diff_fname and os.path.exists(diff_fname):
          result['diff'] = os.path.basename(diff_fname)
      else:
        result['result'] = RESULT_OK

      # Add detailed tolerance information to result
      if tolerance:
        result['tolerance_used'] = True
        result['tolerance_config'] = tolerance

      if stats:
        result['stats'] = stats
        if 'error' in stats:
          result['error'] = stats['error']

    return result

  for test_dir in test_dirs:
    results = []
    output_test_dir = None if not out_dir else os.path.abspath(os.path.join(out_dir, test_dir))
    if output_test_dir:
      mkdir_p(output_test_dir)
    base_test_dir = os.path.abspath(os.path.join(base_dir, test_dir))
    comp_test_dir = os.path.abspath(os.path.join(comparison_dir, test_dir))
    dir_goldens = [
      golden_file for golden_file in all_files if os.path.dirname(golden_file) == base_test_dir
    ]
    if dir_goldens:
      max_workers = min(len(dir_goldens), os.cpu_count() or 4)
      with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as executor:
        results = list(executor.map(
          lambda gf: single_test(base_test_dir, comp_test_dir, gf),
          dir_goldens
        ))
    seen_test_cases = set([r['name'] for r in results])

    # For files that are rendered but not in the golden directory
    comparison_files = glob.glob(os.path.join(comp_test_dir, "*.tif"))
    if filter_patterns:
      comparison_files = [f for f in comparison_files
                          if matches_test_patterns(case_name_of(f), filter_patterns)]
    # This glob is independent of the one above, so it needs the same scoping; otherwise a
    # platform-scoped run would flag another platform's renders as GOLDEN_MISSING.
    if platform:
      comparison_files = [f for f in comparison_files if renderer_platform(f) == platform]

    for base_file in comparison_files:
      test_case = os.path.relpath(base_file, comp_test_dir)
      if test_case not in seen_test_cases:
        results.append({
          'name': test_case,
          'result': GOLDEN_MISSING,
        })

    _mark_accepted(results, accept_patterns)

    if output_test_dir:
      # Namespaced when scoped, because the matrix legs upload into a shared artifact tree and
      # an unqualified 'compare_results.json' would have each leg silently overwrite the other.
      # Unscoped runs keep the original name for backwards compatibility.
      basename = 'compare_results.json' if not platform else f'compare_results_{platform}.json'
      output_fname = os.path.join(output_test_dir, basename)
      results_meta = {
        'results': results,
        'base_dir': os.path.relpath(base_test_dir, output_test_dir),
        'comparison_dir': os.path.relpath(comp_test_dir, output_test_dir)
      }
      with open(output_fname, 'w') as f:
        f.write(json.dumps(results_meta, indent=2))
      important_print(f'Written comparison results for {test_dir} to \n    {output_fname}')
    all_results += results
  return all_results

def _failure_stats(result):
  """Pulls the two numbers worth quoting out of a diffimg result, as strings."""
  stats = result.get('stats') or {}
  max_diff = stats.get('maxDiffFound')
  failing_pixels = stats.get('failingPixelCount')
  return (
    'n/a' if max_diff is None else f'{max_diff}',
    'n/a' if failing_pixels is None else f'{failing_pixels}',
  )

def _failure_line(k):
  line = f"   {k['name']} ({k['result']})"
  if 'stats' in k:
    stats = k['stats']
    if 'maxDiffFound' in stats:
      line += f"\n     Max Diff: {stats['maxDiffFound']}"
    if 'failingPixelCount' in stats:
      line += f"\n     Failing Pixels: {stats['failingPixelCount']}"
  return line

def _unused_accept_patterns(results, accept_patterns, config_case_names=()):
  """The accept patterns that match neither a compared test case nor a case of the test suite.

  A platform-scoped run compares one platform only, so a pattern for the other platform matches
  nothing here; checking the suite's case names as well, across every platform, keeps that from
  being reported. What remains is most likely a typo. The compared results still count on their
  own, because a test the change removed has goldens but no case in the suite.
  """
  names = [case_name_of(r['name']) for r in results] + list(config_case_names)
  return [p for p in accept_patterns if not any(match_test_pattern(n, p) for n in names)]

def _report_to_github(results, failed, accepted=(), unused_accept_patterns=()):
  """Reports failures to the GitHub Actions UI, in addition to the log.

  By the time this runs, the job's log holds several thousand lines of build and render output, so
  the failure list at the end of it is not somewhere a reviewer will look unprompted. An annotation
  per failure puts the test name on the run page and in the Checks view, and the summary table
  makes the whole list readable without opening the log at all.

  This is a no-op outside of Actions, where neither variable is set.
  """
  if os.environ.get('GITHUB_ACTIONS') != 'true':
    return

  for k in failed:
    max_diff, failing_pixels = _failure_stats(k)
    # An annotation is a single line: a literal newline would end it, so anything multi-line has to
    # be encoded. Only the summary is worth spelling out here; the log has the rest.
    print(f"::error title=renderdiff: {k['name']}::{k['result']} "
          f"(max diff {max_diff}, failing pixels {failing_pixels})")
  for k in accepted:
    max_diff, failing_pixels = _failure_stats(k)
    print(f"::warning title=renderdiff (accepted): {k['name']}::{k['result']} "
          f"(max diff {max_diff}, failing pixels {failing_pixels}); accepted by "
          f"RDIFF_ACCEPT_NEW_GOLDENS, the golden will be updated in postsubmit")
  for p in unused_accept_patterns:
    print(f"::warning title=renderdiff: unused accept pattern::RDIFF_ACCEPT_NEW_GOLDENS pattern "
          f"'{p}' matched no compared test case")

  summary_path = os.environ.get('GITHUB_STEP_SUMMARY')
  if not summary_path:
    return

  def table(rows):
    out = [
      '| Test | Result | Max diff | Failing pixels |',
      '| --- | --- | ---: | ---: |',
    ]
    for k in rows:
      max_diff, failing_pixels = _failure_stats(k)
      out.append(f"| `{k['name']}` | {k['result']} | {max_diff} | {failing_pixels} |")
    return out + ['']

  lines = [
    '## Renderdiff',
    '',
    f'Compared {len(results) - len(failed) - len(accepted)} / {len(results)} images successfully.',
    '',
  ]
  if failed:
    lines += table(failed)
  if accepted:
    lines += [
      f'### Accepted ({len(accepted)})',
      '',
      'These differ from their goldens, but match `RDIFF_ACCEPT_NEW_GOLDENS` in the commit '
      'message. They do not fail the run, and postsubmit will replace their goldens.',
      '',
    ] + table(accepted)
  if unused_accept_patterns:
    lines += [
      'These `RDIFF_ACCEPT_NEW_GOLDENS` patterns matched no compared test case: ' +
      ', '.join(f'`{p}`' for p in unused_accept_patterns),
      '',
    ]
  if failed or accepted:
    lines += [
      'Rendered images, goldens and diffs are attached to this run as an artifact.',
    ]
  lines.append('')

  with open(summary_path, 'a') as f:
    f.write('\n'.join(lines))

if __name__ == '__main__':
  parser = ArgParseImpl()
  parser.add_argument('--src', help='Directory of the base of the diff.', required=True)
  parser.add_argument('--dest', help='Directory of the comparison of the diff.')
  parser.add_argument('--out', help='Directory of output for the result of the diff.')
  parser.add_argument('--diffimg', help='Path to the diffimg tool.', required=True)
  parser.add_argument('--test_filter',
                      help=('Filter for the tests to compare: fnmatch patterns separated by commas, '
                            'matched against "{test}.{platform}-{backend}.{target}".'))
  parser.add_argument('--accept_filter',
                      help=('Test cases whose differences are expected, in the --test_filter '
                            'syntax. They are still compared and reported, but do not fail the '
                            'run. This is what RDIFF_ACCEPT_NEW_GOLDENS=<filter> passes.'))
  parser.add_argument('--test', help='Path to test configuration JSON file for tolerance settings.')
  parser.add_argument('--platform',
                      help=('Restrict the comparison to goldens and renders produced by this '
                            'platform (e.g. "desktop" or "web"). Use this when the run only '
                            'rendered one platform, so that the other platform\'s goldens are '
                            'not reported as missing. Also namespaces the output JSON.'))

  args, _ = parser.parse_known_args(sys.argv[1:])

  try:
    accept_patterns = parse_test_filter_arg(args.accept_filter, '--accept_filter') or []
    parse_test_filter_arg(args.test_filter, '--test_filter')
  except TestFilterError as e:
    print(f'Error: {e}', file=sys.stderr)
    sys.exit(2)

  dest = args.dest
  if not dest:
    print('Assume the default renderdiff output folder')
    dest = os.path.join(os.getcwd(), './out/renderdiff')
  assert os.path.exists(dest), f"Destination folder={dest} does not exist."

  if not os.path.exists(args.diffimg):
    print(f"Error: diffimg tool not found at {args.diffimg}")
    sys.exit(1)

  results = _compare_goldens(args.src, dest, args.diffimg, out_dir=args.out,
                             test_filter=args.test_filter, test_config_path=args.test,
                             platform=args.platform, accept_filter=args.accept_filter)

  # Categorize results
  accepted = [k for k in results if k['result'] != RESULT_OK and k.get('accepted')]
  failed = [k for k in results if k['result'] != RESULT_OK and not k.get('accepted')]
  passed = [k for k in results if k['result'] == RESULT_OK]
  config_case_names = []
  if accept_patterns and args.test and os.path.exists(args.test):
    try:
      config_case_names = test_config.parse_from_path(args.test).case_names()
    except Exception as e:
      important_print(f"Warning: Could not parse test config {args.test}: {e}")
  unused_accept_patterns = _unused_accept_patterns(results, accept_patterns, config_case_names)

  # Main summary
  success_count = len(passed)
  important_print(f'Successfully compared {success_count} / {len(results)} images')

  if accepted:
    important_print('Accepted (RDIFF_ACCEPT_NEW_GOLDENS):\n' +
                    '\n'.join(_failure_line(k) for k in accepted))

  if unused_accept_patterns:
    important_print('These RDIFF_ACCEPT_NEW_GOLDENS patterns matched no compared test case:\n' +
                    '\n'.join(f'   {p}' for p in unused_accept_patterns))

  if failed:
    important_print('Failed:\n' + '\n'.join(_failure_line(k) for k in failed))

  _report_to_github(results, failed, accepted, unused_accept_patterns)

  if len(failed) > 0:
    exit(1)