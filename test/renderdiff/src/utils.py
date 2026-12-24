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

import subprocess
import os
import shutil
import argparse
import sys
import pathlib
import re
import shlex
import fnmatch

def execute(cmd,
            cwd=None,
            capture_output=True,
            stdin=None,
            env=None,
            raise_errors=False):
  in_env = os.environ.copy()
  in_env.update(env if env else {})
  home = os.environ['HOME']
  if f'{home}/bin' not in in_env['PATH']:
    in_env['PATH'] = in_env['PATH'] + f':{home}/bin'

  stdout = subprocess.PIPE if capture_output else sys.stdout
  stderr = subprocess.PIPE if capture_output else sys.stdout
  output = ''
  err_output = ''
  return_code = -1
  kwargs = {
      'cwd': cwd,
      'env': in_env,
      'stdout': stdout,
      'stderr': stderr,
      'stdin': stdin,
      'universal_newlines': True
  }
  if capture_output:
    process = subprocess.Popen(shlex.split(cmd), **kwargs)
    output, err_output = process.communicate()
    return_code = process.returncode
  else:
    return_code = subprocess.call(shlex.split(cmd), **kwargs)

  if return_code:
    # Error
    if raise_errors:
      raise subprocess.CalledProcessError(return_code, cmd)
  if output:
    if type(output) != str:
      try:
        output = output.decode('utf-8').strip()
      except UnicodeDecodeError as e:
        print('cannot decode ', output, file=sys.stderr)
  return return_code, (output if return_code == 0 else err_output)

class ArgParseImpl(argparse.ArgumentParser):
  def error(self, message):
    sys.stderr.write('error: %s\n' % message)
    self.print_help()
    sys.exit(1)


PROMPT_YES = 'y'
PROMPT_NO = 'n'
PROMPT_YES_NO = f'{PROMPT_YES}{PROMPT_NO}'

class GetCh:
  def __init__(self):
    pass

  def __call__(self):
    import sys, tty, termios
    fd = sys.stdin.fileno()
    old_settings = termios.tcgetattr(fd)
    try:
      tty.setraw(sys.stdin.fileno())
      ch = sys.stdin.read(1)
    finally:
      termios.tcsetattr(fd, termios.TCSADRAIN, old_settings)
    return ch

getch = GetCh()

def prompt_helper(prompt_str, keys=PROMPT_YES_NO):
  while True:
    print(f'{prompt_str}: [' + ', '.join(keys) + '] => ', end='', flush=True)
    val = getch()
    print(val)
    if val in keys or ord(val) == 3: # If user pressed Ctrl+c
      if ord(val) == 3:
        exit(1)
    return val

def mkdir_p(path_str):
  pathlib.Path(path_str).mkdir(parents=True, exist_ok=True)

def mv_f(src_str, dst_str):
  shutil.move(src_str, dst_str)

def important_print(msg):
  lines = msg.split('\n')
  max_len = max([len(l) for l in lines])
  print('-' * (max_len + 8))
  for line in lines:
    diff = max_len - len(line)
    information = f'--- {line} ' + (' ' * diff) + '---'
    print(information)
  print('-' * (max_len + 8))

# Render artifacts are named '{test}.{platform}-{backend}.{target}.{ext}' (see
# renderers.py), so the renderer that produced an artifact can be recovered from its
# filename alone. Several tools need this -- compare.py to scope a comparison to the
# platform a CI job actually rendered, update_golden.py to avoid deleting another
# platform's goldens -- so the pattern lives here rather than being duplicated.
_RENDERER_SPEC_RE = re.compile(r'\.([A-Za-z0-9]+-[A-Za-z0-9]+)\.[^.]+\.[^.]+$')

def renderer_spec(path_str):
  """Returns the 'platform-backend' an artifact belongs to, or None if unencoded."""
  match = _RENDERER_SPEC_RE.search(os.path.basename(path_str))
  return match.group(1) if match else None

def renderer_platform(path_str):
  """Returns just the 'platform' an artifact belongs to, or None if unencoded."""
  spec = renderer_spec(path_str)
  return spec.split('-')[0] if spec else None

# A test filter is a list of fnmatch patterns, separated by commas, matched against a test case's
# name '{test}.{platform}-{backend}.{target}'. Spaces and tabs around a pattern are ignored, but a
# pattern cannot contain any, so that prose such as 'MSAA not Bloom' is rejected rather than read
# as three patterns. The same syntax is used by --test_filter and by the
# RDIFF_ACCEPT_NEW_GOLDENS=<filter> commit message tag, so that a filter can be tried out locally
# before it is put in a commit message.

class TestFilterError(ValueError):
  pass

def parse_test_patterns(filter_str):
  """Splits a test filter string into its patterns. An empty or None filter yields [].

  Raises TestFilterError when a pattern contains whitespace.
  """
  if not filter_str:
    return []
  patterns = []
  for token in filter_str.split(','):
    token = token.strip(' \t')
    if not token:
      continue
    if any(c.isspace() for c in token):
      raise TestFilterError(
          f"test filter pattern '{token}' contains whitespace; separate patterns with commas")
    patterns.append(token)
  return patterns

def parse_test_filter_arg(filter_str, flag='--test_filter'):
  """Parses a test filter given on the command line, or returns None when it was not given.

  A filter that was given but selects nothing (empty, or only separators) is an error rather than
  no filter at all: falling back to every test would turn a filtered golden update into a full one,
  which deletes the goldens of everything a partial render set left out.
  """
  if filter_str is None:
    return None
  patterns = parse_test_patterns(filter_str)
  if not patterns:
    raise TestFilterError(f"{flag}='{filter_str}' names no test")
  return patterns

def case_name_of(path_str):
  """Returns '{test}.{platform}-{backend}.{target}' for a render artifact path or name."""
  return os.path.splitext(os.path.basename(path_str))[0]

def match_test_pattern(name, pattern):
  """Whether a test case name matches one pattern of a test filter.

  A pattern matches either the whole name, or a leading run of its dot-separated fields, so that
  'MSAA' selects every case of the MSAA test and 'MSAA.desktop-vulkan' every MSAA case on that
  renderer, without having to spell out the trailing '.*'. Matching is case-sensitive on every
  host, so that a filter selects the same cases locally as it does on CI.
  """
  return fnmatch.fnmatchcase(name, pattern) or fnmatch.fnmatchcase(name, pattern + '.*')

def matches_test_patterns(name, patterns):
  """Whether a test case name matches any of the given patterns."""
  return any(match_test_pattern(name, p) for p in patterns)

