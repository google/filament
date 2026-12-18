// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Runs the RDIFF_ACCEPT_NEW_GOLDENS parser of .github/workflows/presubmit.yml against
// commit_msg_vectors.json, which commit_msg.py is held to as well. The parser is taken from the
// workflow itself, between its BEGIN and END markers, so that what is tested is what runs.
//
//   node test/renderdiff/src/check_tag_parser.js
//
// test_schema.py runs this. Prints each mismatch and exits non-zero if there is any.

'use strict';

const fs = require('fs');
const path = require('path');

const WORKFLOW = path.join(__dirname, '..', '..', '..', '.github', 'workflows', 'presubmit.yml');
const VECTORS = path.join(__dirname, 'commit_msg_vectors.json');

const workflow = fs.readFileSync(WORKFLOW, 'utf8');
const match = workflow.match(
    /\/\/ BEGIN renderdiff tag parser\n([\s\S]*?)\/\/ END renderdiff tag parser/);
if (!match) {
  console.error(`No 'renderdiff tag parser' markers in ${WORKFLOW}`);
  process.exit(2);
}
const parser = new Function(
    `${match[1]}\nreturn {renderdiffDescriptionLines, parseRenderdiffAcceptTags};`)();

const { vectors } = JSON.parse(fs.readFileSync(VECTORS, 'utf8'));
let failures = 0;
for (const v of vectors) {
  const r = parser.parseRenderdiffAcceptTags(parser.renderdiffDescriptionLines(v.message));
  const got = r.error
      ? { accept: false, filter: null, error: true }
      : { accept: r.accept, filter: r.filter, error: false };
  if (JSON.stringify(got) !== JSON.stringify(v.expect)) {
    failures++;
    console.error(`FAIL ${v.name}: expected ${JSON.stringify(v.expect)}, ` +
                  `got ${JSON.stringify(got)}`);
  }
}
console.log(`${vectors.length - failures} / ${vectors.length} vectors passed`);
process.exit(failures ? 1 : 0);
