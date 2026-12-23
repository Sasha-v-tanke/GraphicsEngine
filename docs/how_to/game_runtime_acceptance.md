# Game Runtime acceptance — IMPROVE-0085

This checklist distinguishes the existence of a test from an observed successful execution. A passing static check is **not** execution evidence. Historical runs are attributed to their tested revisions; transfer to a later revision requires explicit justification.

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

`GraphicsEngineFirst3DGameInstalled` installs into a separate prefix, builds the separate First3DGameAssets executable against the installed package and executes three CPU asset checks: positive loading and separate missing OBJ and missing PNG cases. It does not create a window and is not GPU acceptance. Run with `ctest --preset ci-lite --no-tests=error -R '^GraphicsEngineFirst3DGameInstalled$' --verbose`. For the full GPU run use the executable and assets command above; a usable display, Vulkan 1.3 presentation device and validation layers are required. The compute-only CI job is not WSI evidence.

The CPU SDK intentionally excludes GraphPresentation. The isolated test configures `FIRST_3D_GAME_ASSETS_ONLY=ON`; the default consumer configuration still builds the full GPU sample.

## Recorded acceptance

### Native evidence (historical)

Native evidence below is for exact source HEAD `7c96a910992261ef31bd70158d2175e9d3da4248`, not a direct execution of a later documentation commit. Native macOS arm64 Vulkan/GLFW Debug build, SDK install and independent full consumer build succeeded. Primary runtime logs and XML are retained separately for independent review. No validation errors were observed in the recorded native runs.

### Historical CI evidence (`7c96a91`)

| Workflow | Run | Result |
| --- | --- | --- |
| CI | [51357087519](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087519) | PASS |
| CodeQL | [51357087546](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087546) | PASS |
| CI infrastructure | [51357087529](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087529) | PASS |
| Performance Hub backend | [51357087533](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087533) | PASS |
| Performance Hub frontend | [51357087563](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357087563) | PASS |

CI includes successful Small/Linux, ASan+UBSan/Linux, Medium/macOS, benchmark catalog and Vulkan compute jobs. Heavy/macOS was skipped. Compute is not WSI evidence. The separate [Admission report 51357078795](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51357078795) concluded `startup_failure`; its cause and merge requirement are not established here.

### CPU acceptance update (2026-12-23)

The following CI evidence is for PR HEAD `d2137f488e304c080a6264a5eda70cd4c0192b00`. The actual CI checkout was `2d49c8712963b202f6e4f80b28cf6fc8a8c33f72`, with parents `2be7b06846d07a3f3ed9da8a0fd45d168b6deb14` and the PR HEAD, and identical tree `8fbc965d05a61d6551e50d0b7ff36825e61b7548` to the PR HEAD.

| Workflow | Run | Result |
| --- | --- | --- |
| CI | [51421217967](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51421217967) | PASS |
| CodeQL | [51421217943](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51421217943) | PASS |
| CI infrastructure | [51421217969](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51421217969) | PASS |
| Performance Hub backend | [51421217980](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51421217980) | PASS |
| Performance Hub frontend | [51421218636](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51421218636) | PASS |

The separate [Admission report 51421213649](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51421213649) concluded `startup_failure`; no cause or merge requirement is inferred.

Both [Small/Linux evidence](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51421217967/artifacts/17702103702) and [ASan+UBSan/Linux evidence](https://github.com/Sasha-v-tanke/GraphicsEngine/actions/runs/51421217967/artifacts/17701310018) were checked against their published SHA256 digests and revision records. Their respective `tests/result/ctest-ci-lite-small.xml` and `tests/result/ctest-ci-sanitizers-small.xml` record 39/39 CTests, zero failures, disabled or skipped. The GameAcceptance system-out in each XML records 3/3 GTests, including the nine-combination matrix and both `MissingObjRejectsRequiredAssetsBeforeRun` and `MissingPngRejectsRequiredAssetsBeforeRun`. The nested installed consumer `Testing/Temporary/LastTest.log` in each artifact records 3/3 CTests: `First3DGameAssets`, `First3DGameMissingObj` and `First3DGameMissingPng`.

Both negative consumer cases explicitly report expected startup rejection, FAILED with IO_ERROR and no lease for the missing resource, and READY for the other asset. The CPU Application tests exercise the same sample-local `LoadRequiredAssets` gate before Run, with no active scene, service startup or submitted/completed/recycled frames. This is compositional CPU evidence, not execution of the full Vulkan constructor.

### Acceptance matrix

| Criterion | Result | Evidence and limits |
| --- | --- | --- |
| Legacy CPU Application, lifecycle, cancellation, service failure, backpressure, repeated Run | PASS | Application small suite in Linux CI; group-level evidence |
| Single Engine/SceneRuntime composition | PASS | GameApplication tests and composition contract |
| WorkerCount 1/2/8 × MaxActiveFrames 1/2/3 | PASS | Native GameAcceptance direct GTest 1/1 on 7c96a91, nine combinations; repeated in CPU 3/3 on d2137f4 |
| Immutable extraction, scene switch/unload, shared mesh retention, selected camera | PASS | GameAcceptance CPU fixture; not proof of GPU resource eviction |
| Clear presentation, empty/no-camera, resize/zero extent/restore, controlled WSI errors | PASS | ApplicationPresentation 7/7, no skips; sample 4 |
| Standard opaque/depth GPU path, resource readiness, ordered completion/recycle | PASS | Full installed First3DGame, exit 0; 240 updates, 239 submitted/completed/recycled, starts/stops 1/1, scene and camera switched |
| Missing assets | PASS (CPU) | Both missing OBJ and missing PNG cases passed in GameAcceptance and installed consumer under Small/Linux and ASan+UBSan on d2137f4; shared production startup gate |
| CPU sanitizer/fault regression | PASS | ASan+UBSan small CI 39/39 on d2137f4 |
| Installed public package and CPU assets | PASS | Native installed CPU consumer 1/1 on 7c96a91; installed CPU consumer 3/3 in both Linux configurations on d2137f4 |
| Input snapshot and callback affinity | PASS | Application tests and public API contract: WindowSize, FramebufferSize, Sequence; worker update/post-update and owner-thread window callbacks |
| Full Time/Input/EventBus | OUT OF SCOPE | Not implemented by this acceptance |
| Window regression | PASS | WindowTests 18/18 and WindowFocus 2/2, no skips |
| Sample 1 executable | INCOMPLETE | Started; terminated by signal 15; repeat timed out. Additional manual compatibility evidence: resize and normal close not demonstrated; Window tests do not replace this executable evidence |
| Samples 2–8 | PASS | All exit 0; sample 2 updates 11/close 1, sample 3 updates 120/close; samples 4–6 counters 240/240/240; samples 7–8 counters 600/600/600; sample 8 loading/ready/empty 8/517/75 |
| Documentation consistency | PARTIAL | This checklist records evidence; external package documentation finding below remains |

No full-task PASS is claimed here. The independent reviewer verified semantic transfer of the historical native positive evidence from 7c96a91 to d2137f4: the sample-local helper preserves mesh/image identities, load order, short-circuit acquisition checks and exception text; the real constructor calls it after shader loading and before sampler/material and scene creation. Engine runtime and tracked assets are unchanged, but sample source is not byte-identical. This is not a new native run. Sample 1 manual evidence remains INCOMPLETE. The CPU and native evidence above retains its original provenance; this documentation update does not itself establish fresh CI results.

### External documentation finding (DOC-04 / P3)

The root README package example requests `COMPONENTS Vulkan GLFW`, while [First application](first_application.md) documents that the installed package does not advertise these components. The successful full consumer uses `find_package(GraphicsEngine REQUIRED CONFIG)`. This inconsistency is outside the current file and requires separate owner/architecture disposition; neither document is changed here.
