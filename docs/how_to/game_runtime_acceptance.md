# Game Runtime acceptance — IMPROVE-0085

This checklist distinguishes the existence of a test from an observed successful execution. A passing static check or previous CI run is **not** a substitute for executing these cases against the PR HEAD.

## Reproduction

From a clean checkout of this PR, with the documented C++23 toolchain and dependencies:

```sh
cmake --preset ci-lite -G Ninja
cmake --build --preset ci-lite
ctest --preset ci-lite --output-on-failure -R 'GraphicsEngine(GameAcceptance|Application)Tests'
cmake --preset ci-sanitizers -G Ninja
cmake --build --preset ci-sanitizers
ctest --preset ci-sanitizers --output-on-failure -R 'GraphicsEngine(GameAcceptance|Application)Tests'
```

With a usable Vulkan 1.3 device and GLFW window system:

```sh
cmake --preset ci-vulkan-glfw -G Ninja -DGRAPHICS_ENGINE_INSTALL=ON
cmake --build --preset ci-vulkan-glfw
ctest --preset ci-vulkan-glfw --output-on-failure -R 'GraphicsEngine(GameAcceptance|Application|ApplicationPresentation)Tests'
sdk_root="$(mktemp -d)"
cmake --install cmake-build-ci-vulkan-glfw --prefix "$sdk_root"
cmake -S samples/sample_9_first_3d_game/consumer -B /tmp/first-3d-game-acceptance -G Ninja -DCMAKE_PREFIX_PATH="$sdk_root"
cmake --build /tmp/first-3d-game-acceptance
/tmp/first-3d-game-acceptance/First3DGame "$(pwd)/samples/sample_9_first_3d_game/assets"
```

When Vulkan/GLFW or the display is unavailable, record **SKIP (environment)** with the failing precondition; do not mark GPU acceptance PASS. Run samples 1–8 separately for compatibility.

## Evidence map

| Criterion | Test or executable | PR-run result |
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

`GraphicsEngineFirst3DGameInstalled` installs into a separate prefix, builds the separate First3DGameAssets executable against the installed package and executes its CPU asset check. It does not create a window and is not GPU acceptance. Run with `ctest --preset ci-lite -R '^GraphicsEngineFirst3DGameInstalled$' --verbose`. For the full GPU run use the executable and assets command above; a usable display, Vulkan 1.3 presentation device and validation layers are required. The compute-only CI job is not WSI evidence.

Prior HEAD 7b407a2: Linux small and ASan/UBSan small passed (run 50358846385); individual successful test output was not retained. New consumer and unload/shared mesh assertions require a fresh run.

The CPU SDK intentionally excludes GraphPresentation. The isolated test configures `FIRST_3D_GAME_ASSETS_ONLY=ON`; the default consumer configuration still builds the full GPU sample. On HEAD 0bede47 both Linux jobs passed GameAcceptance and 36/37 small tests; the installed consumer failed at the GPU-only header. The split requires a fresh CI run.
