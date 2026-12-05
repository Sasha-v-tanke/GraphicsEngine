#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <GraphicsEngine/lib/common/value_codec.h>
#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>

namespace NCommon {

class TypeRegistry;
class CodecCatalog;

namespace NCodecInternal {
struct Budget;
} // namespace NCodecInternal

struct CodecSchemaKey {
    TypeId Type;
    std::uint32_t Version = 0;

    bool operator==(const CodecSchemaKey&) const = default;
};

struct CodecIdentity {
    CodecSchemaKey Key;
    std::uint64_t Fingerprint = 0;

    bool operator==(const CodecIdentity&) const = default;
};

struct CodecShape {
    ECodecKind Kind = ECodecKind::BOOLEAN;
    // Numeric domain. Floating widths are 32 or 64. Wire representation is always 64-bit.
    std::uint8_t Bits = 0;
    std::uint32_t Extent = 0;
    // Structs refer to an exact schema. A scalar enum refers to its stable TypeId (version zero).
    CodecSchemaKey Reference = {};
    // Exactly one element shape for vector, array or string-keyed map.
    std::vector<CodecShape> Elements = {};

    bool operator==(const CodecShape&) const = default;
};

enum class ECodecPresence : std::uint8_t {
    REQUIRED = 1,
    OPTIONAL = 2,
};

enum class ECodecAbsence : std::uint8_t {
    PRESERVE,
    USE_DEFAULT,
};

struct CodecField {
    PropertyId Id;
    CodecShape Shape;
    ECodecPresence Presence = {};
    ECodecAbsence Absence = ECodecAbsence::PRESERVE;
    std::optional<CodecValue> Default = {};
    // Limits and enum sets constrain scalar leaves, including those inside sequences.
    std::optional<PropertyValue> Minimum = {};
    std::optional<PropertyValue> Maximum = {};
    std::vector<PropertyValue> EnumValues = {};
    // Matches the author-assigned complete field type ID for an opaque metadata declaration.
    TypeId DeclaredType = {};
};

struct CodecSchema {
    CodecSchemaKey Key;
    std::vector<CodecField> Fields;
    // The historical layout without per-field presence tags must be explicitly declared locally.
    bool Legacy = false;
};

using CodecRecord = CodecValue::Struct;

struct CodecProjectionRule {
    CodecSchemaKey Writer;
    CodecSchemaKey Reader;
};

class CodecProjection final {
public:
    [[nodiscard]] CodecIdentity GetWriter() const noexcept;
    [[nodiscard]] CodecIdentity GetReader() const noexcept;
    [[nodiscard]] const CodecRecord& GetFields() const noexcept;

private:
    friend class CodecCatalog;

    CodecProjection(CodecIdentity writer, CodecIdentity reader, CodecRecord fields, CodecRecord opaque);

private:
    CodecIdentity m_writer;
    CodecIdentity m_reader;
    CodecRecord m_fields;
    // Values retain all canonical bytes, including nested tags. The exact writer schema supplies their wire metadata.
    CodecRecord m_opaque;
};

class CodecMigration final: private NonTransferable {
public:
    // The input is the validated record for the previous version. Its lifetime is the callback.
    [[nodiscard]] const CodecRecord& GetInput() const noexcept;
    // Build the complete output explicitly. Set validates and copies each field within the shared budget.
    [[nodiscard]] CodecResult<void> Set(PropertyId id, const CodecValue& value);

private:
    friend class CodecCatalog;

    CodecMigration(const CodecCatalog& catalog,
                   const CodecRecord& input,
                   const CodecSchema& target,
                   NCodecInternal::Budget& budget);

private:
    const CodecCatalog& m_catalog;
    const CodecRecord& m_input;
    const CodecSchema& m_target;
    NCodecInternal::Budget& m_budget;
    CodecRecord m_output;
    std::size_t m_size = 4;
    std::optional<CodecError> m_error;
};

struct CodecMigrationStep {
    CodecSchemaKey From;
    CodecSchemaKey To;
    // Trusted local function. Keep it deterministic and side-effect free, including on failure.
    CodecResult<void> (*Apply)(CodecMigration&) = nullptr;
};

// Create validates local declarations, then publishes an owning read-only catalog.
class CodecCatalog final {
public:
    [[nodiscard]] static CodecResult<CodecCatalog> Create(const TypeRegistry& metadata,
                                                          std::vector<CodecSchema> schemas,
                                                          std::vector<CodecProjectionRule> projections = {},
                                                          std::vector<CodecMigrationStep> migrations = {},
                                                          const CodecLimits& limits = {});

    [[nodiscard]] std::optional<CodecIdentity> FindIdentity(CodecSchemaKey key) const noexcept;
    // Returns the present value or an explicitly authorized schema default. The record stays sparse.
    [[nodiscard]] const CodecValue*
    FindValue(CodecSchemaKey key, const CodecRecord& record, PropertyId id) const noexcept;

    // Schema identity travels separately from the canonical record bytes.
    [[nodiscard]] CodecResult<std::vector<std::byte>>
    Encode(CodecIdentity writer, const CodecRecord& record, const CodecLimits& limits = {}) const;
    [[nodiscard]] CodecResult<CodecRecord>
    Decode(CodecIdentity writer, std::span<const std::byte> bytes, const CodecLimits& limits = {}) const;
    [[nodiscard]] CodecResult<CodecProjection> Project(CodecIdentity writer,
                                                       CodecIdentity reader,
                                                       std::span<const std::byte> bytes,
                                                       const CodecLimits& limits = {}) const;
    // A replacement for the visible fields must still conform to the original writer schema.
    [[nodiscard]] CodecResult<std::vector<std::byte>>
    Reencode(const CodecProjection& projection, const CodecRecord& edited, const CodecLimits& limits = {}) const;
    [[nodiscard]] CodecResult<CodecRecord> Migrate(CodecIdentity writer,
                                                   CodecIdentity target,
                                                   std::span<const std::byte> bytes,
                                                   const CodecLimits& limits = {}) const;

private:
    friend class CodecMigration;

    struct Entry {
        CodecSchema Schema;
        std::uint64_t Fingerprint = 0;
    };

    CodecCatalog() = default;
    [[nodiscard]] const Entry* Find(CodecSchemaKey key) const noexcept;
    [[nodiscard]] bool CanProject(CodecSchemaKey writer, CodecSchemaKey reader) const noexcept;
    [[nodiscard]] const CodecSchema& Resolve(CodecIdentity identity, NCodecInternal::Budget& budget) const;
    void ValidateShape(const CodecField& field,
                       const CodecShape& shape,
                       const CodecValue& value,
                       NCodecInternal::Budget& budget,
                       std::size_t depth) const;
    void ValidateRecord(const CodecSchema& schema,
                        const CodecRecord& record,
                        NCodecInternal::Budget& budget,
                        std::size_t depth) const;
    [[nodiscard]] CodecRecord
    DecodeRecord(const CodecSchema& schema, std::span<const std::byte> bytes, NCodecInternal::Budget& budget) const;
    [[nodiscard]] std::vector<std::byte> EncodeRecord(const CodecSchema& schema,
                                                      const CodecRecord& record,
                                                      NCodecInternal::Budget& budget,
                                                      std::span<const CodecRecord::value_type> opaque = {}) const;

private:
    std::vector<Entry> m_entries;
    std::vector<CodecProjectionRule> m_projections;
    std::vector<CodecMigrationStep> m_migrations;
};

} // namespace NCommon
