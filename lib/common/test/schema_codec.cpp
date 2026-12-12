#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

// clang-format off: Preserve the separate project-header group.
#include <GraphicsEngine/lib/common/metadata.h>
#include <GraphicsEngine/lib/common/schema_codec.h>
#include <GraphicsEngine/lib/common/type_registry.h>
#include <GraphicsEngine/lib/common/value_codec.h>
// clang-format on

namespace {

using NCommon::CodecCatalog;
using NCommon::CodecError;
using NCommon::CodecField;
using NCommon::CodecIdentity;
using NCommon::CodecLimits;
using NCommon::CodecMigration;
using NCommon::CodecRecord;
using NCommon::CodecResult;
using NCommon::CodecSchema;
using NCommon::CodecSchemaKey;
using NCommon::CodecShape;
using NCommon::CodecValue;
using NCommon::ECodecAbsence;
using NCommon::ECodecError;
using NCommon::ECodecKind;
using NCommon::ECodecPresence;
using NCommon::EPropertyFlag;
using NCommon::PropertyId;
using NCommon::TypeId;
using NCommon::TypeRegistry;

constexpr TypeId TYPE{101};
constexpr PropertyId COUNT{10};
constexpr PropertyId TITLE{20};
constexpr PropertyId NOTE{30};
constexpr CodecSchemaKey V1{TYPE, 1};
constexpr CodecSchemaKey V2{TYPE, 2};
constexpr CodecSchemaKey V3{TYPE, 3};

constexpr CodecShape INTEGER{.Kind = ECodecKind::SIGNED_INTEGER, .Bits = 32};
constexpr CodecShape STRING{.Kind = ECodecKind::STRING};

CodecValue Integer(std::int64_t value) {
    return {.Data = value};
}

CodecValue String(std::string value) {
    return {.Data = std::move(value)};
}

CodecField Field(PropertyId id, const CodecShape& shape, ECodecPresence presence = ECodecPresence::REQUIRED) {
    return {.Id = id, .Shape = shape, .Presence = presence};
}

template<typename T>
void ExpectError(const CodecResult<T>& result, ECodecError code, CodecSchemaKey key = {}, PropertyId property = {}) {
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().Code, code);
    if (key.Type.IsValid()) {
        EXPECT_EQ(result.error().Type, key.Type);
        EXPECT_EQ(result.error().Version, key.Version);
        EXPECT_EQ(result.error().Property, property);
    }
}

struct Current {
    std::int32_t Count = 0;
    std::string Title;
    std::string Note;
    std::int32_t Cache = 0;
};

void RegisterCurrent(TypeRegistry& registry) {
    registry.Register<Current>(
            TYPE,
            "Current",
            2,
            NCommon::ETypeKind::VALUE,
            {NCommon::MakeProperty<Current, &Current::Count, COUNT.Value>(
                     "Count",
                     {.Flags = EPropertyFlag::PERSISTENT, .Minimum = std::int64_t{0}}),
             NCommon::MakeProperty<Current, &Current::Title, TITLE.Value>(
                     "Title",
                     {.Flags = EPropertyFlag::PERSISTENT, .Default = std::string("title")}),
             NCommon::MakeFieldMetadata<Current, &Current::Note, NOTE.Value>("Note"),
             NCommon::MakeProperty<Current, &Current::Cache, 40>("Cache", {.Flags = EPropertyFlag::TRANSIENT})});
    registry.Freeze();
}

TEST(ValueCodec, UsesStableLittleEndianEncodingAndCanonicalOrder) {
    const auto number = NCommon::EncodeCodecValue({.Data = std::uint64_t{0x0807060504030201ULL}});
    ASSERT_TRUE(number);
    const std::vector<std::byte> expected{
            std::byte{3},
            std::byte{1},
            std::byte{2},
            std::byte{3},
            std::byte{4},
            std::byte{5},
            std::byte{6},
            std::byte{7},
            std::byte{8},
    };
    EXPECT_EQ(*number, expected);
    const CodecValue::Array array{.Elements = {Integer(-27), {.Data = 0.25}, {.Data = true}}};
    const CodecValue::Vector vector{{.Data = array}, String(std::string("a\0z", 3))};
    CodecValue::Map map{{"β", {.Data = vector}}, {"a", String("Сцена 😀")}};
    CodecRecord fields{{{20}, {.Data = map}}, {{10}, {.Data = -0.0}}};
    const auto first = NCommon::EncodeCodecValue({.Data = fields});
    ASSERT_TRUE(first);
    std::ranges::reverse(map);
    fields.front().Value = {.Data = map};
    std::ranges::reverse(fields);
    EXPECT_EQ(NCommon::EncodeCodecValue({.Data = fields}), first);
    const auto decoded = NCommon::DecodeCodecValue(*first);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(NCommon::EncodeCodecValue(*decoded), first);
    EXPECT_EQ(NCommon::EncodeCodecValue({.Data = -0.0}), NCommon::EncodeCodecValue({.Data = 0.0}));
    ExpectError(NCommon::EncodeCodecValue({.Data = std::numeric_limits<double>::infinity()}),
                ECodecError::INVALID_VALUE);
}

TEST(ValueCodec, EnforcesUtf8AndInputBudgets) {
    for (const std::string& invalid: {std::string("\xc0\x80"),
                                      std::string("\xed\xa0\x80"),
                                      std::string("\xf4\x90\x80\x80"),
                                      std::string("\xe2\x82"),
                                      std::string("\xe2\x41\xa1"),
                                      std::string("\x80")}) {
        ExpectError(NCommon::EncodeCodecValue(String(invalid)), ECodecError::INVALID_UTF8);
    }
    std::vector<std::byte> invalid{std::byte{5},
                                   std::byte{1},
                                   std::byte{0},
                                   std::byte{0},
                                   std::byte{0},
                                   std::byte{0xff}};
    ExpectError(NCommon::DecodeCodecValue(invalid), ECodecError::INVALID_UTF8);
    const auto encoded = NCommon::EncodeCodecValue(String("📦"));
    ASSERT_TRUE(encoded);
    EXPECT_TRUE(NCommon::DecodeCodecValue(*encoded, {.MaxBytes = encoded->size()}));
    ExpectError(NCommon::DecodeCodecValue(*encoded, {.MaxBytes = encoded->size() - 1}), ECodecError::LIMIT);
    ExpectError(NCommon::DecodeCodecValue(*encoded, {.MaxAllocation = 4}), ECodecError::LIMIT);
    ExpectError(NCommon::EncodeCodecValue(String("📦"), {.MaxAllocation = encoded->size() - 1}), ECodecError::LIMIT);
    const CodecValue nested{.Data = CodecValue::Vector{{.Data = CodecValue::Vector{Integer(1)}}}};
    const auto bytes = NCommon::EncodeCodecValue(nested, {.MaxNodes = 3, .MaxDepth = 2});
    ASSERT_TRUE(bytes);
    ExpectError(NCommon::EncodeCodecValue(nested, {.MaxDepth = 1}), ECodecError::LIMIT);
    ExpectError(NCommon::DecodeCodecValue(*bytes, {.MaxNodes = 2}), ECodecError::LIMIT);
    ExpectError(NCommon::DecodeCodecValue(*bytes, {.MaxElements = 0}), ECodecError::LIMIT);
    ExpectError(NCommon::DecodeCodecValue(*bytes, {.MaxDepth = 1}), ECodecError::LIMIT);
    std::array claimed{std::byte{6}, std::byte{0xff}, std::byte{0xff}, std::byte{0xff}, std::byte{0xff}};
    ExpectError(NCommon::DecodeCodecValue(claimed), ECodecError::LIMIT);
    const CodecValue duplicate{.Data = CodecValue::Map{{"one", Integer(1)}, {"one", Integer(2)}}};
    ExpectError(NCommon::EncodeCodecValue(duplicate), ECodecError::DUPLICATE);
}

TEST(SchemaCodec, RequiresExplicitCodecAndReconcilesCurrentMetadata) {
    TypeRegistry registry;
    RegisterCurrent(registry);
    const auto withoutCodec = CodecCatalog::Create(registry, {});
    ASSERT_TRUE(withoutCodec);
    EXPECT_FALSE(withoutCodec->FindIdentity(V2));

    CodecField count = Field(COUNT, INTEGER, ECodecPresence::OPTIONAL);
    count.Minimum = std::int64_t{0};
    CodecField title = Field(TITLE, STRING);
    title.Default = String("title");
    CodecField note = Field(NOTE, STRING, ECodecPresence::OPTIONAL);
    note.Absence = ECodecAbsence::USE_DEFAULT;
    note.Default = String("note");
    const auto catalog = CodecCatalog::Create(registry, {{V2, {title, note, count}}});
    ASSERT_TRUE(catalog);
    const CodecIdentity key = *catalog->FindIdentity(V2);
    ExpectError(catalog->Encode(key, {}), ECodecError::MISSING_REQUIRED, V2, TITLE);
    const std::array missing{std::byte{}, std::byte{}, std::byte{}, std::byte{}};
    ExpectError(catalog->Decode(key, missing), ECodecError::MISSING_REQUIRED, V2, TITLE);
    ExpectError(catalog->Encode(key, {{TITLE, String("title")}, {COUNT, Integer(-1)}}),
                ECodecError::INVALID_VALUE,
                V2,
                COUNT);
    const CodecRecord record{{TITLE, String("present")}};
    const auto bytes = catalog->Encode(key, record);
    ASSERT_TRUE(bytes);
    EXPECT_EQ(catalog->Decode(key, *bytes), CodecResult<CodecRecord>{record});
    EXPECT_EQ(catalog->FindValue(V2, record, COUNT), nullptr);
    ASSERT_NE(catalog->FindValue(V2, record, NOTE), nullptr);
    EXPECT_EQ(*catalog->FindValue(V2, record, NOTE), String("note"));

    ExpectError(CodecCatalog::Create(registry, {{V2, {count, title, Field({40}, INTEGER)}}}),
                ECodecError::SCHEMA_MISMATCH,
                V2,
                {40});
    count.Shape.Bits = 64;
    ExpectError(CodecCatalog::Create(registry, {{V2, {count, title}}}), ECodecError::SCHEMA_MISMATCH, V2, COUNT);
}

TEST(SchemaCodec, RestrictsLegacyLayoutToHistoricalVersionsOfKnownTypes) {
    TypeRegistry registry;
    RegisterCurrent(registry);
    const CodecField historicalCount = Field(COUNT, STRING);
    const CodecField forwardCount = Field(COUNT, INTEGER);

    ExpectError(CodecCatalog::Create(registry, {{.Key = V2, .Fields = {forwardCount}, .Legacy = true}}),
                ECodecError::SCHEMA_MISMATCH,
                V2);
    ExpectError(CodecCatalog::Create(registry, {{.Key = V3, .Fields = {forwardCount}, .Legacy = true}}),
                ECodecError::SCHEMA_MISMATCH,
                V3);

    const auto catalog = CodecCatalog::Create(
            registry,
            {{.Key = V1, .Fields = {historicalCount}, .Legacy = true}, {.Key = V3, .Fields = {forwardCount}}});
    ASSERT_TRUE(catalog);
    EXPECT_TRUE(catalog->FindIdentity(V3));
    const auto legacy = catalog->FindIdentity(V1);
    ASSERT_TRUE(legacy);
    const CodecRecord record{{COUNT, String("historical")}};
    const auto bytes = catalog->Encode(*legacy, record);
    ASSERT_TRUE(bytes);
    EXPECT_EQ(catalog->Decode(*legacy, *bytes), CodecResult<CodecRecord>{record});
}

TEST(SchemaCodec, FingerprintsCanonicalDefinitionsAndRejectsInvalidRegistration) {
    TypeRegistry registry;
    registry.Freeze();
    CodecField count = Field(COUNT, INTEGER);
    CodecField title = Field(TITLE, STRING, ECodecPresence::OPTIONAL);
    title.Default = String("x");
    const auto first = CodecCatalog::Create(registry, {{V1, {count, title}}, {V2, {count}}});
    const auto reordered = CodecCatalog::Create(registry, {{V2, {count}}, {V1, {title, count}}});
    ASSERT_TRUE(first);
    ASSERT_TRUE(reordered);
    EXPECT_EQ(first->FindIdentity(V1), reordered->FindIdentity(V1));
    EXPECT_NE(first->FindIdentity(V1)->Fingerprint, first->FindIdentity(V2)->Fingerprint);
    const auto golden = CodecCatalog::Create(registry, {{V1, {count}}});
    ASSERT_TRUE(golden);
    EXPECT_EQ(golden->FindIdentity(V1)->Fingerprint, 0x7c37fc743ece82c8ULL);

    count.Presence = ECodecPresence::OPTIONAL;
    const auto optional = CodecCatalog::Create(registry, {{V1, {count, title}}});
    ASSERT_TRUE(optional);
    EXPECT_NE(optional->FindIdentity(V1), first->FindIdentity(V1));
    title.Absence = ECodecAbsence::USE_DEFAULT;
    const auto withDefault = CodecCatalog::Create(registry, {{V1, {count, title}}});
    ASSERT_TRUE(withDefault);
    EXPECT_NE(optional->FindIdentity(V1), withDefault->FindIdentity(V1));
    ExpectError(CodecCatalog::Create(registry, {{V1, {count}}, {V1, {count}}}), ECodecError::DUPLICATE, V1);
    ExpectError(CodecCatalog::Create(registry, {{V1, {count, count}}}), ECodecError::DUPLICATE, V1, COUNT);
    title.Default.reset();
    ExpectError(CodecCatalog::Create(registry, {{V1, {title}}}), ECodecError::INVALID_SCHEMA, V1, TITLE);
    const CodecField unclassified = {.Id = TITLE, .Shape = STRING};
    ExpectError(CodecCatalog::Create(registry, {{.Key = V1, .Fields = {unclassified}, .Legacy = true}}),
                ECodecError::INVALID_SCHEMA,
                V1,
                TITLE);
    TypeRegistry mutableRegistry;
    ExpectError(CodecCatalog::Create(mutableRegistry, {}), ECodecError::INVALID_SCHEMA);
}

TEST(SchemaCodec, ProjectsConfirmedOptionalWithLosslessAuthoringRoundtrip) {
    TypeRegistry registry;
    registry.Freeze();
    const CodecField count = Field(COUNT, INTEGER);
    const CodecShape map{.Kind = ECodecKind::MAP, .Elements = {STRING}};
    const std::vector<CodecSchema> schemas{
            {V1, {count, Field(TITLE, STRING, ECodecPresence::OPTIONAL)}},
            {V2, {count, Field(NOTE, map, ECodecPresence::OPTIONAL)}},
    };
    const auto catalog = CodecCatalog::Create(registry, schemas, {{V2, V1}, {V1, V2}});
    ASSERT_TRUE(catalog);
    const CodecIdentity writer = *catalog->FindIdentity(V2);
    const CodecIdentity reader = *catalog->FindIdentity(V1);
    const CodecValue opaque{.Data = CodecValue::Map{{"ключ", String(std::string("🗺️\0", 8))}}};
    const auto encoded = catalog->Encode(writer, {{NOTE, opaque}, {COUNT, Integer(7)}});
    ASSERT_TRUE(encoded);
    const auto projection = catalog->Project(writer, reader, *encoded);
    ASSERT_TRUE(projection);
    EXPECT_EQ(projection->GetWriter(), writer);
    EXPECT_EQ(projection->GetReader(), reader);
    EXPECT_EQ(projection->GetFields(), (CodecRecord{{COUNT, Integer(7)}}));
    EXPECT_EQ(catalog->Reencode(*projection, projection->GetFields()), encoded);
    const auto edited = catalog->Reencode(*projection, {{COUNT, Integer(8)}});
    ASSERT_TRUE(edited);
    const CodecRecord expected{{COUNT, Integer(8)}, {NOTE, opaque}};
    EXPECT_EQ(catalog->Decode(projection->GetWriter(), *edited), CodecResult<CodecRecord>{expected});
    ExpectError(catalog->Reencode(*projection, {{COUNT, Integer(7)}, {TITLE, String("extra")}}),
                ECodecError::PROJECTION,
                V1,
                TITLE);
    ExpectError(catalog->Reencode(*projection, {{COUNT, Integer(7)}, {NOTE, opaque}}),
                ECodecError::PROJECTION,
                V1,
                NOTE);
    const auto backward = catalog->Encode(reader, {{COUNT, Integer(7)}, {TITLE, String("old")}});
    ASSERT_TRUE(backward);
    const auto reverse = catalog->Project(reader, writer, *backward);
    ASSERT_TRUE(reverse);
    EXPECT_EQ(catalog->Reencode(*reverse, reverse->GetFields()), backward);

    const auto noProjection = CodecCatalog::Create(registry, schemas);
    ASSERT_TRUE(noProjection);
    ExpectError(noProjection->Project(writer, reader, *encoded), ECodecError::PROJECTION);
    ExpectError(noProjection->Reencode(*projection, projection->GetFields()), ECodecError::PROJECTION);
    ExpectError(catalog->Decode({V3, writer.Fingerprint}, *encoded), ECodecError::UNKNOWN_SCHEMA, V3);
    ExpectError(catalog->Decode({V2, writer.Fingerprint ^ 1U}, *encoded), ECodecError::SCHEMA_MISMATCH, V2);
}

TEST(SchemaCodec, RejectsUnknownRequiredForgedClassificationAndCorruptRecords) {
    TypeRegistry registry;
    registry.Freeze();
    const CodecField count = Field(COUNT, INTEGER);
    const std::vector<CodecSchema> schemas{{V1, {count}}, {V2, {count, Field(TITLE, STRING)}}};
    ExpectError(CodecCatalog::Create(registry, schemas, {{V2, V1}}), ECodecError::UNKNOWN_REQUIRED, V2, TITLE);
    const auto catalog = CodecCatalog::Create(registry, schemas);
    ASSERT_TRUE(catalog);
    const CodecIdentity writer = *catalog->FindIdentity(V2);
    const CodecIdentity reader = *catalog->FindIdentity(V1);
    const auto encoded = catalog->Encode(writer, {{COUNT, Integer(7)}, {TITLE, String("title")}});
    ASSERT_TRUE(encoded);
    ASSERT_GT(encoded->size(), 39U);
    ExpectError(catalog->Project(writer, reader, *encoded), ECodecError::UNKNOWN_REQUIRED, V2, TITLE);
    std::vector<std::byte> corrupt = *encoded;
    corrupt[34] = std::byte{2};
    ExpectError(catalog->Decode(writer, corrupt), ECodecError::SCHEMA_MISMATCH, V2, TITLE);
    corrupt = *encoded;
    corrupt[26] = std::byte{COUNT.Value};
    ExpectError(catalog->Decode(writer, corrupt), ECodecError::DUPLICATE, V2, COUNT);
    corrupt = *encoded;
    corrupt[13] = std::byte{255};
    ExpectError(catalog->Decode(writer, corrupt), ECodecError::MALFORMED, V2, COUNT);
    ExpectError(catalog->Decode({{{999}, 1}, writer.Fingerprint}, *encoded), ECodecError::UNKNOWN_SCHEMA, {{999}, 1});
    ExpectError(catalog->Encode(writer, {{TITLE, String("title")}}), ECodecError::MISSING_REQUIRED, V2, COUNT);
    for (std::size_t size = 0; size < encoded->size(); ++size) {
        EXPECT_FALSE(catalog->Decode(writer, std::span(*encoded).first(size)));
    }

    // Fixed seed and bounded inputs keep malformed-input regression coverage reproducible.
    std::uint32_t state = 17;
    for (unsigned iteration = 0; iteration < 512; ++iteration) {
        corrupt = *encoded;
        state = state * 1664525U + 1013904223U;
        corrupt[state % corrupt.size()] = static_cast<std::byte>(state >> 24U);
        if (const auto decoded = catalog->Decode(writer, corrupt)) {
            EXPECT_EQ(catalog->Encode(writer, *decoded), CodecResult<std::vector<std::byte>>{corrupt});
        }
        const CodecLimits limits{.MaxBytes = 64, .MaxAllocation = 512, .MaxNodes = 16, .MaxElements = 8, .MaxDepth = 4};
        if (const auto decoded = NCommon::DecodeCodecValue(corrupt, limits)) {
            EXPECT_EQ(NCommon::EncodeCodecValue(*decoded), CodecResult<std::vector<std::byte>>{corrupt});
        }
    }
}

TEST(SchemaCodec, ValidatesNestedSchemaAndFixedArrayExtent) {
    TypeRegistry registry;
    registry.Freeze();
    const CodecSchemaKey nested{{102}, 1};
    const CodecShape nestedShape{.Kind = ECodecKind::STRUCT, .Reference = nested};
    const CodecShape array{.Kind = ECodecKind::ARRAY, .Extent = 1, .Elements = {nestedShape}};
    const auto catalog =
            CodecCatalog::Create(registry, {{V1, {Field(COUNT, array)}}, {nested, {Field(TITLE, STRING)}}});
    ASSERT_TRUE(catalog);
    const CodecIdentity writer = *catalog->FindIdentity(V1);
    const CodecValue value{.Data = CodecValue::Array{{{.Data = CodecRecord{{TITLE, String("nested")}}}}}};
    const CodecRecord record{{COUNT, value}};
    const auto encoded = catalog->Encode(writer, record);
    ASSERT_TRUE(encoded);
    EXPECT_EQ(catalog->Decode(writer, *encoded), CodecResult<CodecRecord>{record});
    ExpectError(catalog->Encode(writer, {{COUNT, {.Data = CodecValue::Array{}}}}),
                ECodecError::INVALID_VALUE,
                V1,
                COUNT);
    const CodecValue incomplete{.Data = CodecValue::Array{{{.Data = CodecRecord{}}}}};
    ExpectError(catalog->Encode(writer, {{COUNT, incomplete}}), ECodecError::MISSING_REQUIRED, nested, TITLE);
    ExpectError(CodecCatalog::Create(registry, {{V1, {Field(COUNT, array)}}}), ECodecError::UNKNOWN_SCHEMA, V1, COUNT);

    const auto changed = CodecCatalog::Create(
            registry,
            {{V1, {Field(COUNT, array)}}, {nested, {Field(TITLE, STRING, ECodecPresence::OPTIONAL)}}});
    ASSERT_TRUE(changed);
    EXPECT_NE(changed->FindIdentity(V1), catalog->FindIdentity(V1));
}

CodecResult<void> AddTitle(CodecMigration& migration) {
    const CodecRecord& input = migration.GetInput();
    if (const CodecResult<void> copied = migration.Set(COUNT, input.front().Value); !copied) {
        return copied;
    }
    return migration.Set(TITLE, String("added"));
}

CodecResult<void> RenameAndIncrease(CodecMigration& migration) {
    const CodecRecord& input = migration.GetInput();
    if (const CodecResult<void> updated =
                migration.Set(COUNT, Integer(std::get<std::int64_t>(input.front().Value.Data) + 1));
        !updated) {
        return updated;
    }
    return migration.Set(NOTE, input.back().Value);
}

CodecResult<void> FailAfterWrite(CodecMigration& migration) {
    if (const CodecResult<void> staged = migration.Set(COUNT, Integer(999)); !staged) {
        return staged;
    }
    return std::unexpected(CodecError{ECodecError::MIGRATION_FAILED, {}, NOTE});
}

TEST(SchemaCodec, RunsLegacyMigrationInOrderAndPublishesOnlyCompleteResult) {
    TypeRegistry registry;
    registry.Freeze();
    const CodecField count = Field(COUNT, INTEGER);
    CodecField title = Field(TITLE, STRING);
    title.Default = String("ignored unless explicitly written");
    const std::vector<CodecSchema> schemas{
            {.Key = V1, .Fields = {count}, .Legacy = true},
            {V2, {count, title}},
            {V3, {count, Field(NOTE, STRING)}},
    };
    const auto catalog = CodecCatalog::Create(registry, schemas, {}, {{V2, V3, RenameAndIncrease}, {V1, V2, AddTitle}});
    ASSERT_TRUE(catalog);
    const CodecIdentity legacy = *catalog->FindIdentity(V1);
    const CodecIdentity modern = *catalog->FindIdentity(V3);
    const auto bytes = catalog->Encode(legacy, {{COUNT, Integer(4)}});
    ASSERT_TRUE(bytes);
    EXPECT_EQ(bytes->size(), 25U);
    const CodecRecord expected{{COUNT, Integer(5)}, {NOTE, String("added")}};
    EXPECT_EQ(catalog->Migrate(legacy, modern, *bytes), CodecResult<CodecRecord>{expected});

    const auto other = CodecCatalog::Create(registry, {{V2, {count, title}}});
    ASSERT_TRUE(other);
    ExpectError(other->Decode(legacy, *bytes), ECodecError::UNKNOWN_SCHEMA, V1);
    EXPECT_FALSE(other->Decode(*other->FindIdentity(V2), *bytes));
    ExpectError(catalog->Migrate(legacy, modern, *bytes, {.MaxMigrationSteps = 1}), ECodecError::LIMIT, V1);
    ExpectError(catalog->Migrate(legacy, modern, *bytes, {.MaxBytes = bytes->size()}), ECodecError::LIMIT, V2, COUNT);

    const auto rejects = CodecCatalog::Create(registry, schemas, {}, {{V1, V2, AddTitle}, {V2, V3, FailAfterWrite}});
    ASSERT_TRUE(rejects);
    CodecRecord published{{COUNT, Integer(77)}};
    if (auto candidate = rejects->Migrate(legacy, modern, *bytes)) {
        published = std::move(*candidate);
        ADD_FAILURE() << "Migration unexpectedly produced publishable state";
    }
    EXPECT_EQ(published, (CodecRecord{{COUNT, Integer(77)}}));
    ExpectError(rejects->Migrate(legacy, modern, *bytes), ECodecError::MIGRATION_FAILED, V3, NOTE);
    const auto missingOutput = CodecCatalog::Create(
            registry,
            schemas,
            {},
            {
                    {V1, V2, [](CodecMigration& migration) { return migration.Set(COUNT, Integer(5)); }},
            });
    ASSERT_TRUE(missingOutput);
    ExpectError(missingOutput->Migrate(legacy, modern, *bytes), ECodecError::MISSING_REQUIRED, V2, TITLE);
    const auto missingEdge = CodecCatalog::Create(registry, schemas, {}, {{V1, V2, AddTitle}});
    ASSERT_TRUE(missingEdge);
    ExpectError(missingEdge->Migrate(legacy, modern, *bytes), ECodecError::MISSING_MIGRATION, V2);
    ExpectError(CodecCatalog::Create(registry, schemas, {}, {{V1, V3, AddTitle}}), ECodecError::INVALID_SCHEMA, V1);
}

} // namespace
