# Reproduce the R1 browser verification

Use a fresh checkout of the exact PR commit on Linux with the CI C++ compiler (Clang 23). The
test requires both loopback ports 18079 and 18080, the repository benchmark
build dependencies, Node.js, Python 3.11+, CMake, GNU Make and SQLite development headers.
Use a compiler supported by the repository. The test creates a fresh backend
data directory, builds the benchmark through the UI and writes a real offline
report under the checkout's ignored benchmark output directory.

Run from the repository root:

```bash
git rev-parse HEAD
git status --porcelain
proof_root="$(mktemp -d)"
python3 -m venv "$proof_root/venv"
"$proof_root/venv/bin/python" -m pip install --no-deps -r tools/performance_hub/backend/requirements.lock
"$proof_root/venv/bin/python" -m pip install --no-build-isolation --no-deps -e tools/performance_hub/backend
cmake -S tools/performance_hub/backend/native -B "$proof_root/native"
cmake --build "$proof_root/native" --parallel
npm ci --prefix tools/performance_hub/frontend
npm run build --prefix tools/performance_hub/frontend
npm install --prefix "$proof_root/browser" --no-save playwright-core@1.66.1 axe-core@4.14.1
PLAYWRIGHT_BROWSERS_PATH="$proof_root/browsers" \
  "$proof_root/browser/node_modules/.bin/playwright-core" install --with-deps chromium webkit
set -o pipefail
HUB_E2E_PYTHON="$proof_root/venv/bin/python" \
HUB_E2E_NATIVE="$proof_root/native" \
HUB_E2E_PLAYWRIGHT="$proof_root/browser/node_modules/playwright-core" \
HUB_E2E_AXE="$proof_root/browser/node_modules/axe-core/axe.min.js" \
PLAYWRIGHT_BROWSERS_PATH="$proof_root/browsers" \
  node tools/performance_hub/frontend/e2e/browser.cjs 2>&1 | tee "$proof_root/browser.log"
```

Set `HUB_E2E_CHROMIUM` to an absolute executable path to use a system Chromium.
The script prints browser versions, checked-out SHA, the measured binary hash
and an allowlisted transcript of real DOM checks, API responses and SSE events.
It prints the temporary backend data path containing its backend log and actual
measurement reports. The loopback relay forwards requests and responses and
deliberately drops one SSE connection to exercise reconnect. The run verifies
SSE offsets and the rendered log, and checks that navigating away closes the
connection. It records both saved revisions and verifies the same Runs and
metrics through the real API before and after a backend restart.

With `HUB_E2E_AXE` set, the run prints WCAG 2.0/2.1 A/AA automated findings for
both browsers. The browser also verifies keyboard focus and checkbox selection.
The harness checks catalog failure views with labeled fixtures after the
real-native acceptance. A separate importer timing gate tests the backend's
import cancellation response before releasing the unchanged native importer.

For provenance, the script checks the original runner reports, matches their
JobIds to the published Runs and compares the stored binary fingerprints to
the binary built from the checkout. It then executes the documented
`benchmarks/run.sh` command, imports its real report with the native importer
and checks the actual Runs API and UI. The offline report records the checkout
SHA in Google Benchmark context. The Web Job Runner's measurement command
currently supplies the job identity as context, so those two Runs expose a
null Git commit.

On macOS, the current backend's process supervisor can fail with `EPERM` while
signaling an exited process group leader. This prevents a clean UI Build on
affected hosts. Linux avoids this platform issue without applying a backend
patch to the tested checkout.
