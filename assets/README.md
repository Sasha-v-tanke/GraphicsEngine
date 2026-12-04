# Assets

`Assets` is an offline authoring layer. `AssetId` is a canonical 128-bit persistent identity and is independent of source path, content hashes, `ResourceHandle`, `TypeId`, and `SceneObjectId`.

`CreateMeta(assetRoot, source, meta)` is the only first-discovery operation. The root must already exist; a relative source is resolved against it and must be an existing regular file inside it. Source symlinks, hard-link aliases, root escape and reserved metadata names are rejected. Canonical aliases of the root address the same domain. The caller supplies one authoritative root; independent domains must neither overlap nor nest. Moving or renaming a source must move its `.meta` file with it, preserving the same ID. A copy as a new asset requires a new ID.

Each create opens the stable `.asset-meta.lock` in the canonical root and acquires a POSIX exclusive `flock`, shared by cooperating threads and processes. Waiting is limited to 250 ms; contention returns `asset root busy`. The lock file is never removed on unlock; RAII and process termination release the OS lock. Unsupported locking/filesystems fail without a mutex fallback. Supported deployment is a local POSIX filesystem with working flock and atomic hard-link publication. Unmanaged external edits/copies and VCS merges must be revalidated before registry/cook; they do not participate in this lock protocol.

Under that single lock, creation checks target absence, recursively enumerates entries, sorts all final `.meta` paths and validates every sidecar, including orphans. A transient ID-to-path map rejects existing duplicates and candidate collisions with the ID and conflicting paths. Malformed/unreadable metadata, symlinks, non-regular metadata, traversal errors or scan limits fail closed. IDs already on disk are never changed. The lock remains held through temp-write, sync and atomic no-replace hard-link publication; no new final sidecar is published on failure. This is not a claim of power-loss durability (parent directories are not synced).

`ReadMeta(source)` only validates and reads one sidecar; it never creates metadata and does not establish global uniqueness. The strict, deterministic text format contains `asset_id`, `importer`, `schema_version`, and lexically ordered `setting.<key>` entries.

The reserved `.meta` suffix is detected ASCII-case-insensitively on every filesystem. Only lowercase `.meta` is canonical: `.META` and mixed-case variants fail creation with an explicit error instead of being skipped by the uniqueness scan. Such names are also rejected as source files. Local `ReadMeta` may still resolve a differently cased filename on a case-insensitive filesystem; it does not bypass root validation.

This module has no runtime resource, GPU, or Vulkan ownership.

Reader and writer enforce limits of 65536 total bytes, 4096 bytes per line (excluding LF), and 256 settings. Empty values, CR/LF inside fields and `=` inside setting keys are rejected. Allocation exceptions propagate; serialization completes before creating the temporary file, whose descriptor and name are then guarded by RAII.

Traversal admits at most 4096 entries (including the lock file), 32 levels (root entries are level 1), and 16 MiB of metadata per call. Limits are public constants in `asset_meta.h`. Baseline creation costs O(N + B) plus O(N log N) sorting and O(N) transient memory. There is no persistent registry/cache here; FEATURE-0139 owns snapshots and uniqueness across future active multi-root discovery.

## Offline AssetRegistry

`Find`, `FindTyped` and `Records()` return non-owning views; retain the `shared_ptr` from `Snapshot()` as long as any returned result is used.

Refresh rejects embedded-NUL locators before filesystem access and requires the actual sidecar directory entry to use the exact lowercase `.meta` suffix, including on case-insensitive filesystems.

Sidecar-name checks cache the names of each visited parent directory once per refresh. The total scan is capped at `MAX_REGISTRY_SCAN_ENTRIES` directory entries (16,384); exceeding it fails the refresh without publishing a partial snapshot.

`AssetRegistry::Refresh(root, sources)` receives the complete set of source locators from an authoring/build caller. It does not discover files; mount roots and filesystem discovery belong to FEATURE-0140. Locators are root-relative, normalized paths. Each source and its canonical sidecar must exist as unaliased regular files. The caller supplies a nonempty logical type; importer identity, schema version and import settings come from the validated sidecar. The registry does not map importer names to logical types because no such mapping is defined by this stage.

Refresh builds both AssetId and locator indexes in a private snapshot. Any invalid source, metadata, duplicate ID or locator, or bound violation produces ordered structured diagnostics and leaves the published snapshot unchanged. A successful refresh replaces the complete set: omitted IDs become stale and are absent from the new version, while readers retaining an old snapshot can still inspect it. Writers are serialized in one registry instance; readers acquire an immutable, complete snapshot without a writer lock. No runtime resource handles, GPU objects, discovery, dependency graph or manifest are owned here. Unmanaged file edits between refreshes are visible only after a later refresh; callers must request refresh after an external edit or rename.

The input is bounded to 4096 sources. Snapshot records store only relative locators, not absolute host paths. Enumerating `Records()` is ordered by AssetId; a failed refresh reports diagnostics ordered by locator, code and detail. Exceptions during building leave the old snapshot intact. This is a process-local authoring index; it does not supersede the on-disk uniqueness/locking contract of `CreateMeta`.
