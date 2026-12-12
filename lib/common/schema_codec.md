# Common schema codecs

`value_codec.h` encodes owned logical values. `schema_codec.h` adds trusted type schemas, field validation,
version compatibility and migrations. Source scenes, cooked artifacts, prefabs and saves supply their own
envelope and carry the returned `CodecIdentity` alongside any record bytes.

## Catalog and metadata

Build a `CodecCatalog` from explicit local definitions and a frozen `TypeRegistry`. The catalog owns its
definitions and supports concurrent const operations once created. A definition is keyed by nonzero
`TypeId` and version. Field IDs are nonzero, stable within their type and assigned by the schema author.
For any definition matching the current reflection version, the catalog checks persistent bound
properties, their shape and numeric/enum constraints against `PropertyDescriptor`. A declaration-only
property needs a matching known shape or an explicit, stable ID for its complete field type.
Historical and forward definitions can be supplied locally without C++ bindings.

Declare `Required` or `Optional` for every codec field. Omitting a required field fails, including when it
declares a default. For an absent optional field, `PRESERVE` leaves the field absent and `USE_DEFAULT` makes
the schema default available through `FindValue`. Default lookup keeps the staged record sparse so re-encoding
preserves absence. Codec field declarations exclusively determine requiredness. The codec accepts owned logical values.
Callers represent persistent references using stable IDs.

The catalog computes a separate fingerprint from canonical versioned field definitions and reachable
struct schemas. The fingerprint covers presence, absence/default rules, legacy layout, shapes and validation
constraints. Registration and field order do not affect it. A reader resolves the exact writer key and
fingerprint in its local catalog and checks tags against that trusted definition. Identical data that names
an unregistered schema still fails. Trust derives from local catalog enrollment.

## Value and record bytes

Numbers use fixed-width little-endian representation. Signed integers use two's complement, and floats use
finite IEEE 754 binary64 with zero canonicalized to positive zero. A declared 32-bit float must be exactly
representable as binary32. Bool is one byte, zero or one. Text uses strict UTF-8 with a 32-bit byte length,
including embedded NUL and supplementary code points. Map keys are UTF-8 strings ordered by bytes.
Vectors and arrays preserve element order and use distinct value tags. A schema validates the full shape,
including fixed array extent and referenced struct fields. Generic structs sort entries numerically by
64-bit PropertyId. Counts are unsigned 32-bit integers. Duplicate keys and IDs are errors.

Schema record bytes start with a 32-bit field count. Each field has a 64-bit PropertyId, one byte of schema
presence metadata, a 32-bit payload length and one canonical tagged value. The writer emits fields in ID
order and derives presence from the catalog. Nested structs use the canonical value representation and
their field contracts come from the exact referenced schema. Legacy records omit the presence byte only
when the separately identified, explicitly classified historical definition selects the legacy layout.
Readers reject noncanonical field/key order, trailing bytes, invalid tags, corrupt lengths and metadata
that contradicts the resolved writer definition.

## Projection and migration

A projection is an explicit, directed pair of catalog versions with compatible shared fields. It rejects an
unknown required writer field or a missing required reader field. A confirmed optional writer field absent
from the reader stays in private opaque storage. The projection retains the original writer identity and
canonical field payload, including wire type and presence metadata. `Reencode` keeps that identity and
re-emits the original opaque fields byte for byte. It accepts edits to shared fields that validate under the
writer's contract. Edits that require a new writer field or overwrite an opaque one fail with diagnostics.
Nested struct contracts in a projection are exact. Schema evolution inside a nested struct requires an explicit
migration of the containing record.

Migrations are registered one version at a time. A trusted, deterministic callback receives validated,
immutable input and explicitly builds the next record using `CodecMigration::Set`. Each successful step has
a complete, validated output before it becomes the input to the next step. Newly required fields must be
written by a callback. The caller receives either the final validated record or an error and owns the
publication boundary. Callbacks must keep temporary work bounded and have no external side effects.

Encode, decode, projection and migration enforce byte, element, recursion, node and allocation budgets.
The allocation budget charges cumulative library-requested storage, including temporary staging and sorting
buffers. Migration step count is also bounded. Diagnostics carry the schema's TypeId, version, PropertyId
where applicable and the byte offset for read errors.
