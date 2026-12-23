# Game Runtime acceptance — IMPROVE-0085

This checklist distinguishes the existence of a test from an observed successful execution. A passing static check or previous CI run is **not** a substitute for executing these cases against the PR HEAD.

## Reproduction

From a clean checkout of this PR, with the documented C++23 toolchain and dependencies:

```sh
cmake --preset ci-lite -G Ninja
cmake --build --preset ci-lite
ctest --preset ci-lite --no-tests=error --output-on-failure -R 'GraphicsEngine(GameAcceptance|Application)Tests'
cmake --preset ci-sanitizers -G Ninja
cmake --build --preset ci-sanitizers
ctest --preset ci-sanitizers --no-tests=error --output-on-failure -R 'GraphicsEngine(GameAcceptance|Application)Tests'
```

With a usable Vulkan 1.3 device and GLFW window system:

```sh
cmake --preset ci-vulkan-glfw -G Ninja -DGRAPHICS_ENGINE_INSTALL=ON -DGRAPHICS_ENGINE_BUILD_SAMPLES=ON
cmake --build --preset ci-vulkan-glfw
ctest --preset ci-vulkan-glfw --no-tests=error --output-on-failure -R 'GraphicsEngine(GameAcceptance|Application|ApplicationPresentation)Tests'
sdk_root="$(mktemp -d)"
consumer_build="$(mktemp -d)"
cmake --install cmake-build-ci-vulkan-glfw --prefix "$sdk_root"
cmake -S samples/sample_9_first_3d_game/consumer -B "$consumer_build" -G Ninja -DCMAKE_PREFIX_PATH="$sdk_root"
cmake --build "$consumer_build"
"$consumer_build/First3DGame" "$(pwd)/samples/sample_9_first_3d_game/assets"
```

When Vulkan/GLFW or the display is unavailable, record **SKIP (environment)** with the failing precondition; do not mark GPU acceptance PASS. Run samples 1–8 separately for compatibility. Retain exit codes and logs; sample 1 requires manual resize and normal close.
CTest success alone does not exclude GTest skips. Retain direct GTest XML for GameAcceptance and ApplicationPresentation, check the expected test counts, failures, errors and skipped cases, and record any supported environment skip separately. For direct presentation runs preserve the synchronization validation environment (`VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT`).

## Evidence map (run checklist)

| Criterion | Test or executable | Before execution |
| --- | --- | --- |
| Public Application, manual two-scene lifecycle, worker callbacks, explicit camera selection, completion/recycle across 1/2/8 workers × 1/2/3 frame slots | `application/test/game_acceptance.cpp` — `GameAcceptance.ManualSceneSwitchAndCameraSelectionAcrossWorkerFrameMatrix` | NOT RUN |
| Frame admission, backpressure, shutdown and cancellation, service failure and retry, inactive/no-camera scenes, zero-size restore, repeated Run, disabled CPU path | `application/test/game_application.cpp` | NOT RUN |
| Legacy CPU Application and clear path | `application/test/application.cpp`, `application/test/presentation_runtime.cpp` | NOT RUN |
| GPU resize, minimize, controlled WSI errors, empty/camera scene | `application/test/presentation_heavy.cpp` (`ci-vulkan-glfw`) | NOT RUN |
| GPU resource readiness and standard opaque/depth render path | `renderer/presentation/test/automatic_preparation.cpp`, `samples/sample_9_first_3d_game/main.cpp` | NOT RUN |
| Installed public C++23/CMake package consumer | `samples/sample_9_first_3d_game/consumer/CMakeLists.txt` | NOT RUN |
| CPU ASan/UBSan and injected failure paths | `ci-sanitizers`, Application tests | NOT RUN |
| Input/time event semantics and owner/worker callback affinity | `application/test/application.cpp`, `application/test/game_application.cpp`; compare actual public signatures | NOT RUN |
| Sample compatibility 1–8 | Existing sample executables under `samples/` | NOT RUN |

The matrix is a run checklist, not proof of success. Full Time/Input/EventBus functionality is outside this issue's scope. A CPU-only fake output verifies ordering, identity and lifecycle; it cannot prove actual GPU submit, presentation, or Vulkan synchronization correctness.

## Completion gates

Keep this issue open until the CPU matrix, sanitizer/fault checks, installed consumer and available Vulkan+GLFW tests have recorded outcomes. Record the exact compiler, CMake version, device/driver, command, test result and any supported environment skips. Findings requiring Scene publication, World commit, FrameScheduler, ResourceIdentity or public Application API changes belong to their owners, not this PR.

## Installed consumer regression

`GraphicsEngineFirst3DGameInstalled` installs into a separate prefix, builds the separate First3DGameAssets executable against the installed package and executes its CPU asset check. It does not create a window and is not GPU acceptance. Run with `ctest --preset ci-lite --no-tests=error -R '^GraphicsEngineFirst3DGameInstalled$' --verbose`. For the full GPU run use the executable and assets command above; a usable display, Vulkan 1.3 presentation device and validation layers are required. The compute-only CI job is not WSI evidence.

The CPU SDK intentionally excludes GraphPresentation. The isolated test configures `FIRST_3D_GAME_ASSETS_ONLY=ON`; the default consumer configuration still builds the full GPU sample.

## Recorded acceptance

Evidence below is for exact source HEAD `7c96a910992261ef31bd70158d2175e9d3da4248`, not a direct execution of a later documentation commit. Native macOS arm64 Vulkan/GLFW Debug build, SDK install and independent full consumer build succeeded. Primary runtime logs and XML are retained separately for independent review. No validation errors were observed in the recorded native runs.

### CI evidence

| Workflow | Run | Result |
| --- | --- | --- |
| CI | [51357087519](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087519) | PASS |
| CodeQL | [51357087546](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087546) | PASS |
| CI infrastructure | [51357087529](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087529) | PASS |
| Performance Hub backend | [51357087533](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087533) | PASS |
| Performance Hub frontend | [51357087563](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087563) | PASS |

CI includes successful Small/Linux, ASan+UBSan/Linux, Medium/macOS, benchmark catalog and Vulkan compute jobs. Heavy/macOS was skipped. Compute is not WSI evidence. The separate [Admission report 51357078795](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357078795) concluded `startup_failure`; its cause and merge requirement are not established here.

### Acceptance matrix

| Criterion | Result | Evidence and limits |
| --- | --- | --- |
| Legacy CPU Application, lifecycle, cancellation, service failure, backpressure, repeated Run | PASS | Application small suite in Linux CI; group-level evidence |
| Single Engine/SceneRuntime composition | PASS | GameApplication tests and composition contract |
| WorkerCount 1/2/8 × MaxActiveFrames 1/2/3 | PASS | GameAcceptance direct GTest 1/1, nine combinations |
| Immutable extraction, scene switch/unload, shared mesh retention, selected camera | PASS | GameAcceptance CPU fixture; not proof of GPU resource eviction |
| Clear presentation, empty/no-camera, resize/zero extent/restore, controlled WSI errors | PASS | ApplicationPresentation 7/7, no skips; sample 4 |
| Standard opaque/depth GPU path, resource readiness, ordered completion/recycle | PASS | Full installed First3DGame, exit 0; 240 updates, 239 submitted/completed/recycled, starts/stops 1/1, scene and camera switched |
| Missing assets | PARTIAL | Negative missing-assets execution not individually established by retained evidence |
| CPU sanitizer/fault regression | PASS | ASan+UBSan small CI group |
| Installed public package and CPU assets | PASS | Installed consumer CTest 1/1; Linux small group |
| Input snapshot and callback affinity | PASS | Application tests and public API contract: WindowSize, FramebufferSize, Sequence; worker update/post-update and owner-thread window callbacks |
| Full Time/Input/EventBus | OUT OF SCOPE | Not implemented by this acceptance |
| Window regression | PASS | WindowTests 18/18 and WindowFocus 2/2, no skips |
| Sample 1 executable | INCOMPLETE | Started; terminated by signal 15; repeat timed out. Manual resize and normal close not demonstrated; Window tests do not replace this executable evidence |
| Samples 2–8 | PASS | All exit 0; sample 2 updates 11/close 1, sample 3 updates 120/close; samples 4–6 counters 240/240/240; samples 7–8 counters 600/600/600; sample 8 loading/ready/empty 8/517/75 |
| Documentation consistency | PARTIAL | This checklist records evidence; external package documentation finding below remains |

No full-task PASS is claimed. Native evidence may be considered for a later documentation-only HEAD only after verifying identical executable sources, build configuration, tests and assets; independent review decides whether to accept that transfer.

### External documentation finding

The root README package example requests `COMPONENTS Vulkan GLFW`, while [First application](first_application.md) documents that the installed package does not advertise these components. The successful full consumer uses `find_package(GraphicsEngine REQUIRED CONFIG)`. This inconsistency is outside the current file and requires separate owner/architecture disposition; neither document is changed here.
