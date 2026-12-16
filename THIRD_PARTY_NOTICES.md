# Third-party notices: pp-cpp-comms

The third-party code pp-cpp-comms carries that can reach a consumer's binary or package is Opus, vendored unchanged.
What it fetches besides is used only to build or test. The pp repositories it pins carry their own notices.

A product that pins this repository joins this file to its own notices, as for every repository it pins (pp-specs
cpp-source-layout CS023). `third_party/UPSTREAM.json` lists the components below, and
`scripts/check/check_third_party_notices.py` keeps this file in step with it, with `third_party/` and with what the
build fetches. That script is pp-cpp-common's, copied unchanged.

## Shipped

### Opus

- **Version:** 1.5.2 (tag `v1.5.2`, commit `ddbe48383984d56acd9e1ab6a090c54ca6b735a6`)
- **Source:** https://github.com/xiph/opus
- **Licence:** `BSD-3-Clause`
- **In this repository:** `third_party/opus`: media's audio codec (calls and voice messages), in a GUI build
- **Changed by pp:** no: upstream's tag file for file; pp builds it with its own CMake options (`cmake/PpCommsDependencies.cmake`), outside the tree

#### `third_party/opus/COPYING`

```text
Copyright 2001-2023 Xiph.Org, Skype Limited, Octasic,
                    Jean-Marc Valin, Timothy B. Terriberry,
                    CSIRO, Gregory Maxwell, Mark Borgerding,
                    Erik de Castro Lopo, Mozilla, Amazon

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

- Redistributions of source code must retain the above copyright
notice, this list of conditions and the following disclaimer.

- Redistributions in binary form must reproduce the above copyright
notice, this list of conditions and the following disclaimer in the
documentation and/or other materials provided with the distribution.

- Neither the name of Internet Society, IETF or IETF Trust, nor the
names of specific contributors, may be used to endorse or promote
products derived from this software without specific prior written
permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Opus is subject to the royalty-free patent licenses which are
specified at:

Xiph.Org Foundation:
https://datatracker.ietf.org/ipr/1524/

Microsoft Corporation:
https://datatracker.ietf.org/ipr/1914/

Broadcom Corporation:
https://datatracker.ietf.org/ipr/1526/
```

#### `third_party/opus/LICENSE_PLEASE_READ.txt`

```text
Contributions to the collaboration shall not be considered confidential.

Each contributor represents and warrants that it has the right and
authority to license copyright in its contributions to the collaboration.

Each contributor agrees to license the copyright in the contributions
under the Modified (2-clause or 3-clause) BSD License or the Clear BSD License.

Please see the IPR statements submitted to the IETF for the complete
patent licensing details:

Xiph.Org Foundation:
https://datatracker.ietf.org/ipr/1524/

Microsoft Corporation:
https://datatracker.ietf.org/ipr/1914/

Skype Limited:
https://datatracker.ietf.org/ipr/1602/

Broadcom Corporation:
https://datatracker.ietf.org/ipr/1526/
```

## Build and test only

### GoogleTest

- **Version:** 1.14.0 (tag `v1.14.0`)
- **Source:** https://github.com/google/googletest
- **Licence:** `BSD-3-Clause`
- **In this repository:** `cmake/consumers/live/CMakeLists.txt`: the CI consumer check's own, as a project outside pp brings its own
- **Changed by pp:** no

### zlib

- **Version:** 1.3.1 (tag `v1.3.1`)
- **Source:** https://github.com/madler/zlib
- **Licence:** `Zlib`
- **In this repository:** `cmake/consumers/live/CMakeLists.txt`: the CI consumer check's own, as a project outside pp brings its own
- **Changed by pp:** no
