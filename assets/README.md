# Assets

`Assets` is an offline authoring layer. `AssetId` is a canonical 128-bit persistent identity and is independent of source path, content hashes, `ResourceHandle`, `TypeId`, and `SceneObjectId`.

`CreateMeta(assetRoot, source, meta)` assigns an ID on first import. The root must already exist; a relative source is resolved against it and must be an existing regular file inside it. Source symlinks, hard-link aliases, root escape and reserved metadata names are rejected. Canonical aliases of the root address the same domain. The caller supplies one authoritative root; independent domains must neither overlap nor nest. Moving or renaming a source must move its `.meta` file with it, preserving the same ID. A copy as a new asset requires a new ID.

Each create opens the stable `.asset-meta.lock` in the canonical root and acquires a POSIX exclusive `flock`, shared by cooperating threads and processes. Waiting is limited to 250 ms; contention returns `asset root busy`. The lock file is never removed on unlock; RAII and process termination release the OS lock. Unsupported locking/filesystems fail without a mutex fallback. Supported deployment is a local POSIX filesystem with working flock and atomic hard-link publication. Unmanaged external edits/copies and VCS merges must be revalidated before registry/cook; they do not participate in this lock protocol.

Under that single lock, creation checks target absence, recursively enumerates entries, sorts all final `.meta` paths and validates every sidecar, including orphans. A transient ID-to-path map rejects existing duplicates and candidate collisions with the ID and conflicting paths. Malformed/unreadable metadata, symlinks, non-regular metadata, traversal errors or scan limits fail closed. IDs already on disk are never changed. The lock remains held through temp-write, sync and atomic no-replace hard-link publication; no new final sidecar is published on failure. This is not a claim of power-loss durability (parent directories are not synced).

`ReadMeta(source)` only validates and reads one sidecar; it never creates metadata and does not establish global uniqueness. The strict, deterministic text format contains `asset_id`, `importer`, `schema_version`, and lexically ordered `setting.<key>` entries.

The reserved `.meta` suffix is detected ASCII-case-insensitively on every filesystem. Only lowercase `.meta` is canonical: `.META` and mixed-case variants fail creation with an explicit error instead of being skipped by the uniqueness scan. Such names are also rejected as source files. Local `ReadMeta` may still resolve a differently cased filename on a case-insensitive filesystem; it does not bypass root validation.

This module has no runtime resource, GPU, or Vulkan ownership.

## Runtime manifest

`RuntimeManifest::Build` accepts a complete table of typed asset/subasset records and a complete catalog of
available `(ArtifactKey, variant)` pairs. Each record maps a stable `AssetId`, optional importer-owned subasset
key and logical type to one artifact per profile. Keys are lowercase 64-character SHA-256 identifiers supplied
by the cooker; this layer validates their syntax and catalog membership, but does not calculate content hashes
or read artifact payloads. Profiles, variants and types use the `AssetRef` token grammar. A missing catalog key
or variant, duplicate mapping, missing hard dependency or hard dependency profile, wrong dependency type or hard
cycle rejects the candidate.
Missing soft and optional dependencies remain in the returned dependency table for later fallback policy.

`Resolve(AssetRef<T>, profile)` returns `ResourceIdentity::FromAsset(type, "asset/<AssetId>[/<subasset>]")` and the chosen
artifact pair. The identity is independent of host source roots and stays the same across profiles; the selected
artifact may differ. `ResourceIdentity::FromPath` remains available for legacy callers. This module never opens
packages, calls `ResourceManager`, or prepares GPU resources.

Manifest resolution constructs the `ASSET` domain of `ResourceIdentity`, including through `ResolveTyped`.
The legacy constructor and `FromPath` construct the separate `LEGACY` domain. Equal class/key text therefore
does not alias one ResourceManager entry. Both domains use the stable global scope; no mount-specific scope is
introduced. Existing binary consumers of `ResourceIdentity` must be rebuilt.

The canonical binary v1 format uses little-endian lengths, ordered records and catalog entries, an eight-byte
magic, version, exact payload length and a 64-bit FNV-1a payload integrity hash. This hash detects accidental
damage; it is not an authenticity check. Decoding rejects trailing data, noncanonical order, invalid fields,
bad lengths and unsupported versions. Input and output are capped at 16 MiB, with at most 65,536 records,
artifacts, variants and dependency edges each, plus 64 profiles per record. `Build` checks nested counts, string
lengths and the exact encoded size before copying input tables; `Encode` reserves only a validated bounded size.
Allocation failures during construction propagate.
`RuntimeManifestStore::Publish`
validates and allocates an entire candidate before swapping its `shared_ptr` under a mutex. Readers retaining
`Snapshot()` see one complete generation, including after a failed publication.

## Authoring dependencies

`DependencyGraph::Update` consumes a complete table of importer or metadata edges and a retained
`RegistrySnapshot`. Each edge identifies the source and target by `AssetId`, an optional stable subasset key,
the expected logical type and parent schema version, policy, origin, and stable provenance token. A missing
hard target or subasset, type or schema mismatch, invalid edge, or hard cycle rejects the update without
changing the published graph. Missing soft and optional references stay in `Edges()` and appear in sorted
`Unresolved()` diagnostics. Soft and optional edges do not constrain the hard dependency order.

The immutable graph snapshot owns its registry snapshot. Keep the graph snapshot alive while reading its
tables. `TopologicalOrder()` includes each currently registered asset once, with hard dependencies before
consumers and AssetId ordering for ties. Inputs are limited to 65,536 edges and 4,096 changed source IDs.
Writers are serialized; concurrent readers can retain an earlier complete snapshot.

`Update` returns the sorted affected IDs. Importers pass changed source IDs after reimport; changing an
edge also marks its source. Invalidation propagates through hard reverse edges from both the old and new
graph, so removing an edge still reaches existing dependents. Repeating an identical table with no changed
sources returns an empty affected set. This is authoring invalidation only: the caller remains responsible
for publishing registry and subasset snapshots before building a matching graph, and for supplying source
content changes. The caller must pass added and removed AssetIds, including IDs absent from the new registry,
and source changes whose edge table did not change. No runtime manifest or loading policy is produced here.

## Typed AssetRef and subassets

`AssetRef<T>` stores an `AssetId` and an optional importer-owned subasset key. A consumer specializes
`AssetTypeTag<T>::Value` with the stable logical type used by the authoring registry. The type tag is checked
when parsing a serialized reference and when resolving it against a retained `RegistrySnapshot`. C++ RTTI,
source paths and import array positions never form persistent identity. The strict text representation is
`asset_id=<32 lowercase hex>`, `type=<tag>`, and an optional `subasset=<key>`, each terminated by LF.
Tags, keys and provenance are at most 64 ASCII characters: a lowercase letter followed by lowercase letters,
digits, underscores or hyphens. Importers must preserve keys across reordering and reject ambiguous provenance.

`AssetRegistry::PublishSubassets` takes the complete subasset table and replaces it atomically. Each row
names its parent `AssetId`, stable local key, stable provenance and logical type. The same key may occur under
different parents. Duplicate keys, repeated provenance within a parent, missing parents and invalid fields
produce structured diagnostics and leave the published snapshot intact. A parent/key cannot be reassigned to
another provenance or type, and a parent/provenance cannot acquire another key. These reservations remain in
the registry snapshot when a subasset disappears or its live mapping is invalidated. Resolution uses only live
rows and returns the parent registry record or a structured error; it never creates a runtime resource handle.
A retained snapshot owns its mapping and stays valid across later publications. Both refresh paths carry live
rows only when source bytes can be fingerprinted and match, and importer metadata and logical parent type agree.
A `.meta` preserving rename with unchanged source bytes keeps its rows; changed or unverifiable source bytes
invalidate them while retaining the identity reservations. Importers publish a complete live
mapping after reimport. The caller must keep sources quiescent through refresh and publication, as with the
existing registry contract. Live and historical subasset counts are each limited to 65,536. The reservations
are process-local. Across registry reconstruction, each importer must own a canonical, injective mapping from
permanent, never reused provenance to key within each parent `AssetId`, independent of order and process. An
importer update must not silently change a key's meaning. If it cannot guarantee this mapping or provenance is
ambiguous, it must reject the import or use its own specified durable mapping; this registry does not persist one.

Reader and writer enforce limits of 65536 total bytes, 4096 bytes per line (excluding LF), and 256 settings. Empty values, CR/LF inside fields and `=` inside setting keys are rejected. Allocation exceptions propagate; serialization completes before creating the temporary file, whose descriptor and name are then guarded by RAII.

Traversal admits at most 4096 entries (including the lock file), 32 levels (root entries are level 1), and 16 MiB of metadata per call. Limits are public constants in `asset_meta.h`. Baseline creation costs O(N + B) plus O(N log N) sorting and O(N) transient memory. Multi-root uniqueness is checked by the registry during discovery.

## Offline AssetRegistry

`Find`, `FindTyped` and `Records()` return non-owning views; retain the `shared_ptr` from `Snapshot()` as long as any returned result is used.

Refresh rejects embedded-NUL locators before filesystem access and requires the actual sidecar directory entry to use the exact lowercase `.meta` suffix, including on case-insensitive filesystems.

Sidecar-name checks cache the names of each visited parent directory once per refresh. The total scan is capped at `MAX_REGISTRY_SCAN_ENTRIES` directory entries (16,384); exceeding it fails the refresh without publishing a partial snapshot.

`AssetRegistry::Refresh(root, sources)` receives the complete set of source locators from an authoring/build caller. Locators are root-relative, normalized paths. Each source and its canonical sidecar must exist as unaliased regular files. The caller supplies a nonempty logical type; importer identity, schema version and import settings come from the validated sidecar.

Refresh builds both AssetId and locator indexes in a private snapshot. Any invalid source, metadata, duplicate ID or locator, or bound violation produces ordered structured diagnostics and leaves the published snapshot unchanged. A successful refresh replaces the complete set. Omitted IDs become stale and readers retaining an old snapshot can still inspect them. Writers are serialized in one registry instance. Readers acquire an immutable, complete snapshot without a writer lock.

The input is bounded to 4096 sources. Snapshot records store only relative locators, not absolute host paths. Enumerating `Records()` is ordered by AssetId; a failed refresh reports diagnostics ordered by locator, code and detail. Exceptions during building leave the old snapshot intact. This is a process-local authoring index; it does not supersede the on-disk uniqueness/locking contract of `CreateMeta`.

## Named mounts and discovery

Call `AssetRegistry::RefreshDiscovered(mounts, resolveType)` with the complete set of local authoring roots. Each `AssetMount` has a logical name and a directory on the current machine. Mount names start with an ASCII letter or digit and may also contain underscores and hyphens. Name collisions are case-insensitive. Duplicate and nested physical roots are rejected. The directories are resolved at scan time and stay out of the registry records and discovery report.

`MakeAssetLocator("base", "meshes/ship.obj")` constructs `base:meshes/ship.obj`. Locators preserve spelling and require slash-separated UTF-8 path components. Empty components, dot segments, absolute paths, colons, backslashes and ASCII control characters are rejected. Lookup uses the exact locator. Discovery rejects sibling names that collide under default Unicode 17.0 case folding, independent of the filesystem's case policy. Original UTF-8 spelling is preserved, including the filesystem's normalization form.

Discovery walks directories in bytewise name order. File and directory symlinks, hard-link aliases, special files and noncanonical metadata names fail the scan. Sources use an exact lowercase `.meta` sidecar. The source basename follows the explicit registry refresh policy. The exact `.asset-meta.lock` basename and case variants of the `.meta` suffix are reserved. Directories containing the `.meta.tmp.` marker and nested directories named `.asset-meta.lock` can contain sources. Regular unpaired files, including the lock file and unpublished temporary metadata, are ignored. A legacy source with `.meta.tmp.` in its basename is indexed when it has a sidecar. `CreateMeta` reserves the literal lowercase marker when assigning new metadata.

An orphan sidecar is reported and its ID participates in the uniqueness check across all active mounts. Valid orphans are returned in a successful report. Scan errors and any orphans encountered before failure are returned together on failure. A malformed or duplicate sidecar leaves the published snapshot unchanged.

The resolver maps each validated locator and sidecar to its nonempty, single-line logical type. It runs synchronously in locator order while holding the registry writer lock. It may read `Snapshot()`. Recursive refreshes on the same registry are invalid. Resolver and allocation exceptions propagate without publishing. Callers must keep the mounted trees quiescent during each offline scan, including external edits and other authoring operations.

Each scan compares the staged sources to the current snapshot by `AssetId` and returns additions, removals, moves and modifications in locator order. Move the sidecar along with the source to preserve its ID across names or mounts. A move takes precedence when the same asset also changes in that scan. At the same locator, the SHA-256 fingerprint of the source bytes and semantic changes to the registry record determine modification. Equal file sizes and timestamps can accompany an edit. A timestamp-only change preserves the snapshot and version. Adding or removing only valid orphans is reflected in the report.

Fingerprinting streams source bytes in 64 KiB chunks. `AssetDiscoveryLimits` defaults to 256 MiB per source and 1 GiB across the scan. A zero byte limit admits empty sources. Either budget failure returns `LIMIT_EXCEEDED` with the affected locator and leaves the snapshot unchanged. Unreadable sources or a length change while reading return `INVALID_SOURCE`.

Each scan allows up to 64 mounts, 16,384 entries in total, 32 directory levels, 4,096 tracked sources and 16 MiB of sidecar data. A relative locator path is limited to 4,096 bytes and a mount name to 64 bytes. Discovery is CPU-only and uses the installed `GraphicsEngine/assets/asset_registry.h` API.
