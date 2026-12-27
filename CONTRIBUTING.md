# Contributing

## Branch and pull request flow

`main` is protected by a repository ruleset:

- **Every change goes through a pull request.** Direct pushes to `main` are
  rejected (`GH013`).
- **One approving review is required**, and the author of the pull request
  cannot approve their own pull request. Ask another member of `GenzLTD` to
  review.
- **All three CI checks must pass** before the pull request can be merged.
- Force-pushes and branch deletions are rejected.

The ruleset has no bypass actors, so neither an administrator nor
`--admin` can merge around it. If a check is broken, fix the check — do not
work around the gate.

## Required checks

| Check | What it covers |
| --- | --- |
| `host tests` | device-link framing + session state machine, on the build machine |
| `PlatformIO firmware build (CoreS3-Lite)` | the badge firmware compiles |
| `PlatformIO firmware build (StickS3)` | the gateway firmware compiles |

All three run on every pull request, without path filters. A required check
that never reports blocks the pull request forever, so the workflow is
deliberately unconditional.

## Running the checks locally

Host tests (no board needed):

```bash
git clone --depth 1 --branch v7.4.3 https://github.com/bblanchon/ArduinoJson.git .deps/ArduinoJson
g++ -std=c++17 -Wall -Wextra -Werror -Wno-unused-parameter \
    -isystem .deps/ArduinoJson/src -Itests/stubs -Isrc \
    tests/test_link_protocol.cpp src/link/LinkFramer.cpp src/link/LinkSession.cpp \
    -o build/host-tests
./build/host-tests
```

Firmware:

```bash
pio run -e m5stack-cores3
pio run -e m5stack-sticks3
```

The host tests use GCC 14 on CI. Older compilers do not report
`-Wdangling-reference`, so reproduce with a current GCC to see the same
warnings the gate sees.

## Dependencies

Every dependency in `platformio.ini` is pinned to an exact version. An
unpinned dependency lets an upstream release turn an unrelated pull request
red, which a required status check must never do. When bumping a dependency,
bump the matching pin in `.github/workflows/ci.yml` (ArduinoJson) as well.

## Protocol changes

The device-link v1 contract is defined in `GenzLTD/ImartOS`
(`docs/device-link-v1.md`). If a change touches the constants under
`src/link/`, say so in the pull request — the cross-repository contract
check compares them against that document.
