# Copyright (C) 2025 The Android Open Source Project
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

import sys
import re

from utils import execute, ArgParseImpl

RDIFF_UPDATE_GOLDEN_STR = 'RDIFF_BRANCH'
RDIFF_ACCEPT_NEW_GOLDENS_STR = 'RDIFF_ACCEPT_NEW_GOLDENS'

RE_BRANCH = rf"{RDIFF_UPDATE_GOLDEN_STR}(?:\s)?\=(?:\s)?([a-zA-Z0-9\s\-\/]+)"

# Either the bare tag, which accepts new goldens for every test, or the tag followed by '=' and a
# test filter, which accepts them only for the test cases the filter selects. The tag has to start
# its line, so an indented example of it in prose does not count:
#
#   RDIFF_ACCEPT_NEW_GOLDENS
#   RDIFF_ACCEPT_NEW_GOLDENS=MSAA, Bloom.desktop-vulkan.*
#
# The filter is a list of fnmatch patterns separated by commas, in the syntax of --test_filter (see
# parse_test_patterns in utils.py).
#
# This parser is duplicated in JavaScript in the check-verification job of
# .github/workflows/presubmit.yml. Both are run against commit_msg_vectors.json by test_schema.py,
# so change the two together and add a vector. The expressions use only ASCII space and tab for
# whitespace, and no '.', because Python and JavaScript disagree about which characters '\s', '.'
# and str.strip() cover.
RE_ACCEPT = rf"^{RDIFF_ACCEPT_NEW_GOLDENS_STR}(?:[ \t]*=([^\n]*))?$"

# What a filter may contain. Besides keeping typos out, this keeps anything a shell would interpret
# out of a value that ends up on the command line of the CI jobs.
RE_ACCEPT_FILTER = r"^[A-Za-z0-9_\-.*?!\[\], \t]*$"

# Stripped from the end of each line of the description, and nothing else: leading indentation is
# kept, so that an indented example of a tag is not read as the tag.
_TRAILING_BLANKS = ' \t\r'

class CommitMessageError(Exception):
  pass

def _parse_commit(commit_str):
  lines = commit_str.split('\n')
  if len(lines) >= 5:
    commit, author, date, _, title, *desc = lines
  else:
    print(commit_str, file=sys.stderr)
    return (commit_str, '', '')

  commit = commit.split(' ')[1]
  title = title.strip()

  desc = [l.rstrip(_TRAILING_BLANKS) for l in desc[1:]]
  while len(desc) > 0 and len(desc[0]) == 0:
    desc = desc[1:]

  return (
    commit,
    title,
    desc
  )

def parse_golden_branch(description):
  """The RDIFF_BRANCH named in the description, or 'main' when there is none."""
  for line in description:
    m = re.match(RE_BRANCH, line)
    if m:
      return m.group(1)
  return 'main'

def parse_accept_new_goldens(description):
  """Reads the RDIFF_ACCEPT_NEW_GOLDENS tags of a commit description.

  Returns (accept, test_filter):
    - (False, None) when there is no tag,
    - (True, None) when new goldens are accepted for every test, and
    - (True, '<patterns>') when they are accepted only for the test cases the filter selects. The
      patterns are joined with commas.

  A description can hold several tags, since a pull request's commit messages are read together.
  Their filters add up, and a bare tag anywhere accepts every test. A tag with an empty or
  malformed filter raises CommitMessageError rather than being read as either of the others,
  because accepting every golden by mistake hides regressions, and ignoring the tag fails a
  presubmit the author expected to pass.
  """
  accept = False
  accept_all = False
  patterns = []
  for line in description:
    m = re.match(RE_ACCEPT, line)
    if not m:
      continue
    accept = True
    if m.group(1) is None:
      accept_all = True
      continue
    value = m.group(1)
    if not re.match(RE_ACCEPT_FILTER, value):
      raise CommitMessageError(
          f"'{line}': a {RDIFF_ACCEPT_NEW_GOLDENS_STR} filter may only contain test name "
          f"characters, the wildcards '*?[]!', commas and spaces")
    line_patterns = []
    for token in value.split(','):
      token = token.strip(' \t')
      if not token:
        continue
      if ' ' in token or '\t' in token:
        raise CommitMessageError(
            f"'{line}': '{token}' contains a space; separate the patterns of a "
            f"{RDIFF_ACCEPT_NEW_GOLDENS_STR} filter with commas")
      line_patterns.append(token)
    if not line_patterns:
      raise CommitMessageError(
          f"'{line}' names no test. Write {RDIFF_ACCEPT_NEW_GOLDENS_STR} alone to accept new "
          f"goldens for every test.")
    for p in line_patterns:
      if p not in patterns:
        patterns.append(p)

  if not accept:
    return (False, None)
  if accept_all:
    return (True, None)
  return (True, ','.join(patterns))

if __name__ == "__main__":
  parser = ArgParseImpl()
  parser.add_argument('--file', help='A file containing the commit message')
  parser.add_argument('--mode', choices=['branch', 'accept_new_goldens'], default='branch',
                      help=('branch: print the RDIFF_BRANCH, or "main". accept_new_goldens: exit '
                            'with 0 when RDIFF_ACCEPT_NEW_GOLDENS is present and 1 when it is not, '
                            'and print its test filter, which is empty when every test is '
                            'accepted. Exits with 2 when the tag is malformed.'))
  args, _ = parser.parse_known_args(sys.argv[1:])

  if not args.file:
    msg = sys.stdin.read()
  else:
    with open(args.file, 'r') as f:
      msg = f.read()

  commit, title, description = _parse_commit(msg)

  if args.mode == 'accept_new_goldens':
    try:
      accept, test_filter = parse_accept_new_goldens(description)
    except CommitMessageError as e:
      print(f'Error: {e}', file=sys.stderr)
      sys.exit(2)
    if not accept:
      sys.exit(1)
    print(test_filter or '')
    sys.exit(0)

  # args.mode == 'branch'
  print(parse_golden_branch(description))
