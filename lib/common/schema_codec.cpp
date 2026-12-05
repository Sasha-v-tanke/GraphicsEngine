#include "schema_codec.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <GraphicsEngine/lib/common/codec_io.h>
#include <GraphicsEngine/lib/common/type_registry.h>

namespace NCommon {

namespace {

using NCodecInternal::Budget;
using NCodecInternal::Reader;
using NCodecInternal::Writer;

using RecordField = CodecRecord::value_type;

auto KeyOrder(CodecSchemaKey key) noexcept {
    return std::tuple{key.Type.Value, key.Version};
}

void SetContext(Budget& budget, CodecSchemaKey key, PropertyId property = {}) {
    budget.Context.Type = key.Type;
    budget.Context.Version = key.Version;
    budget.Context.Property = property;
}

const CodecField* FindField(const CodecSchema& schema, PropertyId id) {
    const auto field = std::ranges::lower_bound(schema.Fields, id.Value, {}, [](const CodecField& candidate) {
        return candidate.Id.Value;
    });
    return field != schema.Fields.end() && field->Id == id ? &*field : nullptr;
}

std::vector<const RecordField*>
SortFields(const CodecRecord& fields, std::span<const RecordField> opaque, Budget& budget) {
    if (opaque.size() > std::numeric_limits<std::size_t>::max() - fields.size()) {
        budget.Fail(ECodecError::LIMIT);
    }
    const std::size_t count = fields.size() + opaque.size();
    budget.Elements(count);
    budget.Allocate(count, sizeof(const RecordField*));
    std::vector<const RecordField*> sorted;
    sorted.reserve(count);
    for (const RecordField& field: fields) {
        sorted.push_back(&field);
    }
    for (const RecordField& field: opaque) {
        sorted.push_back(&field);
    }
    std::ranges::sort(sorted, {}, [](const RecordField* field) { return field->Id.Value; });
    return sorted;
}

bool IsNumeric(ECodecKind kind) {
    return kind == ECodecKind::SIGNED_INTEGER || kind == ECodecKind::UNSIGNED_INTEGER || kind == ECodecKind::FLOAT;
}

bool IsSequence(ECodecKind kind) {
    return kind == ECodecKind::VECTOR || kind == ECodecKind::ARRAY || kind == ECodecKind::MAP;
}

const CodecShape& Leaf(const CodecShape& shape) {
    const CodecShape* leaf = &shape;
    while (!leaf->Elements.empty()) {
        leaf = &leaf->Elements.front();
    }
    return *leaf;
}

void ValidateDeclaration(const CodecShape& shape, Budget& budget, std::size_t depth) {
    budget.Value(depth);
    const ECodecKind kind = shape.Kind;
    if (kind < ECodecKind::BOOLEAN || kind > ECodecKind::STRUCT ||
        shape.Elements.size() != static_cast<std::size_t>(IsSequence(kind)) ||
        (kind != ECodecKind::ARRAY && shape.Extent != 0)) {
        budget.Fail(ECodecError::INVALID_SCHEMA);
    }
    const bool isIntegral = kind == ECodecKind::SIGNED_INTEGER || kind == ECodecKind::UNSIGNED_INTEGER;
    const bool validBits = IsNumeric(kind) ? (shape.Bits == 32 || shape.Bits == 64 ||
                                              (isIntegral && (shape.Bits == 8 || shape.Bits == 16)))
                                           : shape.Bits == 0;
    if (!validBits ||
        (kind == ECodecKind::STRUCT && (!shape.Reference.Type.IsValid() || shape.Reference.Version == 0)) ||
        (kind != ECodecKind::STRUCT &&
         (shape.Reference.Version != 0 || (!isIntegral && shape.Reference.Type.IsValid())))) {
        budget.Fail(ECodecError::INVALID_SCHEMA);
    }
    if (IsSequence(kind)) {
        ValidateDeclaration(shape.Elements.front(), budget, depth + 1);
    }
}

bool IsNumberInRange(const CodecShape& shape, const PropertyValue& value) {
    if (shape.Kind == ECodecKind::SIGNED_INTEGER) {
        const std::int64_t* number = std::get_if<std::int64_t>(&value);
        const std::int64_t maximum = std::numeric_limits<std::int64_t>::max() >> (64 - shape.Bits);
        return number != nullptr && *number >= -maximum - 1 && *number <= maximum;
    }
    if (shape.Kind == ECodecKind::UNSIGNED_INTEGER) {
        const std::uint64_t* number = std::get_if<std::uint64_t>(&value);
        const std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max() >> (64 - shape.Bits);
        return number != nullptr && *number <= maximum;
    }
    const double* number = std::get_if<double>(&value);
    return number != nullptr && std::isfinite(*number) &&
           (shape.Bits == 64 || (std::abs(*number) <= std::numeric_limits<float>::max() &&
                                 static_cast<double>(static_cast<float>(*number)) == *number));
}

void ValidateRules(CodecField& field, Budget& budget) {
    const CodecShape& leaf = Leaf(field.Shape);
    const auto isNumericValue = [&leaf](const PropertyValue& value) {
        return IsNumeric(leaf.Kind) && IsNumberInRange(leaf, value);
    };
    budget.Elements(field.EnumValues.size());
    if ((field.Minimum && !isNumericValue(*field.Minimum)) || (field.Maximum && !isNumericValue(*field.Maximum)) ||
        (field.Minimum && field.Maximum && *field.Minimum > *field.Maximum) ||
        std::ranges::any_of(field.EnumValues,
                            [&isNumericValue](const PropertyValue& value) { return !isNumericValue(value); }) ||
        (!field.EnumValues.empty() && !leaf.Reference.Type.IsValid()) ||
        (leaf.Kind != ECodecKind::STRUCT && leaf.Reference.Type.IsValid() && field.EnumValues.empty())) {
        budget.Fail(ECodecError::INVALID_SCHEMA);
    }
    std::ranges::sort(field.EnumValues);
    if (std::ranges::adjacent_find(field.EnumValues) != field.EnumValues.end()) {
        budget.Fail(ECodecError::DUPLICATE);
    }
}

bool MatchMetadataShape(const CodecShape& shape, std::span<const PropertyType> layers, TypeId reference) {
    if (layers.empty()) {
        return false;
    }
    const PropertyType& layer = layers.front();
    if (layer.Kind == EPropertyKind::VECTOR || layer.Kind == EPropertyKind::ARRAY) {
        const ECodecKind expected = layer.Kind == EPropertyKind::VECTOR ? ECodecKind::VECTOR : ECodecKind::ARRAY;
        return shape.Kind == expected && shape.Extent == layer.Extent &&
               MatchMetadataShape(shape.Elements.front(), layers.subspan(1), reference);
    }
    if (layers.size() != 1 || shape.Bits != layer.Bits || shape.Reference.Type != reference) {
        return false;
    }
    switch (layer.Kind) {
    case EPropertyKind::BOOLEAN:
        return shape.Kind == ECodecKind::BOOLEAN;
    case EPropertyKind::SIGNED_INTEGER:
        return shape.Kind == ECodecKind::SIGNED_INTEGER;
    case EPropertyKind::UNSIGNED_INTEGER:
        return shape.Kind == ECodecKind::UNSIGNED_INTEGER;
    case EPropertyKind::FLOAT:
        return shape.Kind == ECodecKind::FLOAT;
    case EPropertyKind::STRING:
        return shape.Kind == ECodecKind::STRING;
    case EPropertyKind::ENUM:
        return shape.Kind == (layer.IsSigned ? ECodecKind::SIGNED_INTEGER : ECodecKind::UNSIGNED_INTEGER);
    case EPropertyKind::OBJECT:
        return shape.Kind == ECodecKind::STRUCT;
    case EPropertyKind::VECTOR:
    case EPropertyKind::ARRAY:
        break;
    }
    return false;
}

bool MatchesBindingDefault(const CodecField& field, const PropertyValue& metadataDefault) {
    return std::visit(
            [&field]<typename T>(const T& value) {
                if constexpr (std::is_same_v<T, PropertyCollectionSize>) {
                    return false;
                } else {
                    const T* codecDefault = std::get_if<T>(&field.Default->Data);
                    return codecDefault != nullptr && *codecDefault == value;
                }
            },
            metadataDefault);
}

void MatchMetadata(const CodecSchema& schema,
                   const TypeDescriptor& type,
                   const TypeRegistry& registry,
                   Budget& budget) {
    if (type.GetKind() == ETypeKind::ENUM) {
        budget.Fail(ECodecError::SCHEMA_MISMATCH);
    }
    for (const CodecField& field: schema.Fields) {
        budget.Context.Property = field.Id;
        const PropertyDescriptor* property = type.FindProperty(field.Id);
        if (property == nullptr) {
            budget.Fail(ECodecError::SCHEMA_MISMATCH);
        }
        if (property->Binding == nullptr) {
            const bool matches = property->DeclaredTypeId.IsValid()
                                       ? field.DeclaredType == property->DeclaredTypeId
                                       : !field.DeclaredType.IsValid() &&
                                                 MatchMetadataShape(field.Shape, property->DeclaredType, {});
            if (!matches) {
                budget.Fail(ECodecError::SCHEMA_MISMATCH);
            }
            continue;
        }
        const PropertyOptions& options = property->Binding->GetOptions();
        if (field.DeclaredType.IsValid() || !HasPropertyFlag(options.Flags, EPropertyFlag::PERSISTENT) ||
            !MatchMetadataShape(field.Shape, property->Binding->GetType(), options.ReferencedType) ||
            field.Minimum != options.Minimum || field.Maximum != options.Maximum ||
            field.EnumValues != options.EnumValues ||
            (options.Default && field.Default && !IsSequence(field.Shape.Kind) &&
             !MatchesBindingDefault(field, *options.Default))) {
            budget.Fail(ECodecError::SCHEMA_MISMATCH);
        }
        const CodecShape& leaf = Leaf(field.Shape);
        if (leaf.Kind == ECodecKind::STRUCT) {
            const auto nested = registry.Find(leaf.Reference.Type);
            if (!nested || nested->GetSchemaVersion() != leaf.Reference.Version) {
                budget.Fail(ECodecError::SCHEMA_MISMATCH);
            }
        }
    }
    for (const PropertyDescriptor& property: type.GetFields()) {
        if (property.Binding && HasPropertyFlag(property.Binding->GetOptions().Flags, EPropertyFlag::PERSISTENT) &&
            FindField(schema, property.Id) == nullptr) {
            budget.Context.Property = property.Id;
            budget.Fail(ECodecError::SCHEMA_MISMATCH);
        }
    }
    budget.Context.Property = {};
}

void WriteShape(Writer& writer, const CodecShape& shape) {
    writer.Number(static_cast<std::uint8_t>(shape.Kind), 1);
    writer.Number(shape.Bits, 1);
    writer.Number(shape.Extent, 4);
    writer.Number(shape.Reference.Type.Value, 8);
    writer.Number(shape.Reference.Version, 4);
    if (!shape.Elements.empty()) {
        WriteShape(writer, shape.Elements.front());
    }
}

void WriteConstraint(Writer& writer, const PropertyValue& value) {
    // Validation restricts these variants to the three numeric alternatives.
    if (const std::int64_t* number = std::get_if<std::int64_t>(&value)) {
        writer.Number(static_cast<std::uint8_t>(ECodecKind::SIGNED_INTEGER), 1);
        writer.Number(std::bit_cast<std::uint64_t>(*number), 8);
    } else if (const std::uint64_t* unsignedNumber = std::get_if<std::uint64_t>(&value)) {
        writer.Number(static_cast<std::uint8_t>(ECodecKind::UNSIGNED_INTEGER), 1);
        writer.Number(*unsignedNumber, 8);
    } else {
        writer.Number(static_cast<std::uint8_t>(ECodecKind::FLOAT), 1);
        const double floatNumber = std::get<double>(value);
        writer.Number(std::bit_cast<std::uint64_t>(floatNumber == 0.0 ? 0.0 : floatNumber), 8);
    }
}

void WriteSchema(Writer& writer, const CodecSchema& schema, Budget& budget) {
    writer.Number(schema.Key.Type.Value, 8);
    writer.Number(schema.Key.Version, 4);
    writer.Number(schema.Legacy, 1);
    writer.Number(schema.Fields.size(), 4);
    for (const CodecField& field: schema.Fields) {
        SetContext(budget, schema.Key, field.Id);
        writer.Number(field.Id.Value, 8);
        writer.Number(static_cast<std::uint8_t>(field.Presence), 1);
        writer.Number(static_cast<std::uint8_t>(field.Absence), 1);
        writer.Number(field.DeclaredType.Value, 8);
        WriteShape(writer, field.Shape);
        writer.Number(field.Default.has_value(), 1);
        if (field.Default) {
            writer.Value(*field.Default, 0);
        }
        writer.Number(field.Minimum.has_value(), 1);
        if (field.Minimum) {
            WriteConstraint(writer, *field.Minimum);
        }
        writer.Number(field.Maximum.has_value(), 1);
        if (field.Maximum) {
            WriteConstraint(writer, *field.Maximum);
        }
        writer.Number(field.EnumValues.size(), 4);
        for (const PropertyValue& value: field.EnumValues) {
            WriteConstraint(writer, value);
        }
    }
}

void CheckProjection(const CodecSchema& writer, const CodecSchema& reader, Budget& budget) {
    SetContext(budget, writer.Key);
    if (writer.Key.Type != reader.Key.Type || writer.Key == reader.Key) {
        budget.Fail(ECodecError::PROJECTION);
    }
    for (const CodecField& field: writer.Fields) {
        budget.Context.Property = field.Id;
        const CodecField* target = FindField(reader, field.Id);
        if (target == nullptr) {
            if (field.Presence == ECodecPresence::REQUIRED) {
                budget.Fail(ECodecError::UNKNOWN_REQUIRED);
            }
        } else if (target->Shape != field.Shape || target->Presence != field.Presence ||
                   target->Absence != field.Absence ||
                   (field.Absence == ECodecAbsence::USE_DEFAULT && target->Default != field.Default) ||
                   target->Minimum != field.Minimum || target->Maximum != field.Maximum ||
                   target->EnumValues != field.EnumValues || target->DeclaredType != field.DeclaredType) {
            budget.Fail(ECodecError::PROJECTION);
        }
    }
    for (const CodecField& field: reader.Fields) {
        if (field.Presence == ECodecPresence::REQUIRED && FindField(writer, field.Id) == nullptr) {
            SetContext(budget, reader.Key, field.Id);
            budget.Fail(ECodecError::MISSING_REQUIRED);
        }
    }
}

template<typename Validate>
void CheckFields(const CodecSchema& schema,
                 std::span<const RecordField* const> sorted,
                 Budget& budget,
                 Validate validate) {
    std::size_t index = 0;
    for (const CodecField& field: schema.Fields) {
        if (index < sorted.size() && sorted[index]->Id.Value < field.Id.Value) {
            budget.Context.Property = sorted[index]->Id;
            budget.Fail(ECodecError::SCHEMA_MISMATCH);
        }
        if (index == sorted.size() || sorted[index]->Id != field.Id) {
            if (field.Presence == ECodecPresence::REQUIRED) {
                budget.Context.Property = field.Id;
                budget.Fail(ECodecError::MISSING_REQUIRED);
            }
            continue;
        }
        budget.Context.Property = field.Id;
        validate(field, sorted[index]->Value);
        ++index;
        if (index < sorted.size() && sorted[index]->Id == field.Id) {
            budget.Fail(ECodecError::DUPLICATE);
        }
    }
    if (index < sorted.size()) {
        budget.Context.Property = sorted[index]->Id;
        budget.Fail(ECodecError::SCHEMA_MISMATCH);
    }
}

} // namespace

CodecProjection::CodecProjection(CodecIdentity writer, CodecIdentity reader, CodecRecord fields, CodecRecord opaque)
    : m_writer(writer)
    , m_reader(reader)
    , m_fields(std::move(fields))
    , m_opaque(std::move(opaque)) {
}

CodecIdentity CodecProjection::GetWriter() const noexcept {
    return m_writer;
}

CodecIdentity CodecProjection::GetReader() const noexcept {
    return m_reader;
}

const CodecRecord& CodecProjection::GetFields() const noexcept {
    return m_fields;
}

const CodecCatalog::Entry* CodecCatalog::Find(CodecSchemaKey key) const noexcept {
    const auto entry = std::ranges::lower_bound(m_entries, KeyOrder(key), {}, [](const Entry& candidate) {
        return KeyOrder(candidate.Schema.Key);
    });
    return entry != m_entries.end() && entry->Schema.Key == key ? &*entry : nullptr;
}

bool CodecCatalog::CanProject(CodecSchemaKey writer, CodecSchemaKey reader) const noexcept {
    const auto pair = std::tuple{KeyOrder(writer), KeyOrder(reader)};
    const auto rule = std::ranges::lower_bound(m_projections, pair, {}, [](const CodecProjectionRule& candidate) {
        return std::tuple{KeyOrder(candidate.Writer), KeyOrder(candidate.Reader)};
    });
    return rule != m_projections.end() && rule->Writer == writer && rule->Reader == reader;
}

std::optional<CodecIdentity> CodecCatalog::FindIdentity(CodecSchemaKey key) const noexcept {
    if (const Entry* entry = Find(key)) {
        return CodecIdentity{key, entry->Fingerprint};
    }
    return {};
}

const CodecValue* CodecCatalog::FindValue(CodecSchemaKey key, const CodecRecord& record, PropertyId id) const noexcept {
    const auto item = std::ranges::find_if(record, [id](const RecordField& field) { return field.Id == id; });
    if (item != record.end()) {
        return &item->Value;
    }
    if (const Entry* entry = Find(key)) {
        const CodecField* field = FindField(entry->Schema, id);
        if (field != nullptr && field->Absence == ECodecAbsence::USE_DEFAULT) {
            return &*field->Default;
        }
    }
    return nullptr;
}

const CodecSchema& CodecCatalog::Resolve(CodecIdentity identity, Budget& budget) const {
    SetContext(budget, identity.Key);
    const Entry* entry = Find(identity.Key);
    if (entry == nullptr) {
        budget.Fail(ECodecError::UNKNOWN_SCHEMA);
    }
    if (identity.Fingerprint != entry->Fingerprint) {
        budget.Fail(ECodecError::SCHEMA_MISMATCH);
    }
    return entry->Schema;
}

void CodecCatalog::ValidateShape(const CodecField& field,
                                 const CodecShape& shape,
                                 const CodecValue& value,
                                 Budget& budget,
                                 std::size_t depth) const {
    budget.Depth(depth);
    if (value.GetKind() != shape.Kind) {
        budget.Fail(ECodecError::INVALID_VALUE);
    }
    switch (shape.Kind) {
    case ECodecKind::SIGNED_INTEGER:
    case ECodecKind::UNSIGNED_INTEGER:
    case ECodecKind::FLOAT: {
        PropertyValue numeric;
        if (shape.Kind == ECodecKind::SIGNED_INTEGER) {
            numeric = std::get<std::int64_t>(value.Data);
        } else if (shape.Kind == ECodecKind::UNSIGNED_INTEGER) {
            numeric = std::get<std::uint64_t>(value.Data);
        } else {
            numeric = std::get<double>(value.Data);
        }
        if (!IsNumberInRange(shape, numeric) || (field.Minimum && numeric < *field.Minimum) ||
            (field.Maximum && numeric > *field.Maximum) ||
            (!field.EnumValues.empty() && !std::ranges::binary_search(field.EnumValues, numeric))) {
            budget.Fail(ECodecError::INVALID_VALUE);
        }
        return;
    }
    case ECodecKind::ARRAY:
    case ECodecKind::VECTOR: {
        const CodecValue::Vector& items = shape.Kind == ECodecKind::ARRAY
                                                ? std::get<CodecValue::Array>(value.Data).Elements
                                                : std::get<CodecValue::Vector>(value.Data);
        if (shape.Kind == ECodecKind::ARRAY && items.size() != shape.Extent) {
            budget.Fail(ECodecError::INVALID_VALUE);
        }
        for (const CodecValue& item: items) {
            ValidateShape(field, shape.Elements.front(), item, budget, depth + 1);
        }
        return;
    }
    case ECodecKind::MAP:
        for (const CodecValue::MapEntry& item: std::get<CodecValue::Map>(value.Data)) {
            ValidateShape(field, shape.Elements.front(), item.Value, budget, depth + 1);
        }
        return;
    case ECodecKind::STRUCT: {
        const Entry* nested = Find(shape.Reference);
        const CodecError previous = budget.Context;
        ValidateRecord(nested->Schema, std::get<CodecRecord>(value.Data), budget, depth + 1);
        budget.Context = previous;
        return;
    }
    case ECodecKind::BOOLEAN:
    case ECodecKind::STRING:
        return;
    }
}

void CodecCatalog::ValidateRecord(const CodecSchema& schema,
                                  const CodecRecord& record,
                                  Budget& budget,
                                  std::size_t depth) const {
    SetContext(budget, schema.Key);
    const auto sorted = SortFields(record, {}, budget);
    CheckFields(schema, sorted, budget, [&](const CodecField& field, const CodecValue& value) {
        ValidateShape(field, field.Shape, value, budget, depth);
    });
}

CodecRecord
CodecCatalog::DecodeRecord(const CodecSchema& schema, std::span<const std::byte> bytes, Budget& budget) const {
    SetContext(budget, schema.Key);
    Reader reader(budget, bytes);
    const std::size_t count = reader.Count(schema.Legacy ? 14 : 15, sizeof(RecordField));
    CodecRecord record;
    record.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const PropertyId id{reader.Number(8)};
        budget.Context.Property = id;
        if (!record.empty() && id.Value <= record.back().Id.Value) {
            budget.Fail(id == record.back().Id ? ECodecError::DUPLICATE : ECodecError::MALFORMED);
        }
        const CodecField* field = FindField(schema, id);
        if (field == nullptr || (!schema.Legacy && reader.Number(1) != static_cast<std::uint8_t>(field->Presence))) {
            budget.Fail(ECodecError::SCHEMA_MISMATCH);
        }
        const std::span<const std::byte> payload = reader.Bytes(static_cast<std::size_t>(reader.Number(4)));
        Reader valueReader(budget, payload, reader.GetOffset() - payload.size());
        CodecValue value = valueReader.Value(0);
        valueReader.Finish();
        ValidateShape(*field, field->Shape, value, budget, 0);
        record.emplace_back(id, std::move(value));
    }
    reader.Finish();
    for (const CodecField& field: schema.Fields) {
        if (field.Presence == ECodecPresence::REQUIRED &&
            !std::ranges::binary_search(record, field.Id.Value, {}, [](const RecordField& item) {
                return item.Id.Value;
            })) {
            budget.Context.Property = field.Id;
            budget.Fail(ECodecError::MISSING_REQUIRED);
        }
    }
    return record;
}

std::vector<std::byte> CodecCatalog::EncodeRecord(const CodecSchema& schema,
                                                  const CodecRecord& record,
                                                  Budget& budget,
                                                  std::span<const RecordField> opaque) const {
    SetContext(budget, schema.Key);
    const auto sorted = SortFields(record, opaque, budget);
    return NCodecInternal::Write(budget, [&](Writer& writer) {
        SetContext(budget, schema.Key);
        writer.Number(sorted.size(), 4);
        CheckFields(schema, sorted, budget, [&](const CodecField& field, const CodecValue& value) {
            writer.Number(field.Id.Value, 8);
            if (!schema.Legacy) {
                writer.Number(static_cast<std::uint8_t>(field.Presence), 1);
            }
            writer.SizedValue(value);
            ValidateShape(field, field.Shape, value, budget, 0);
        });
    });
}

CodecResult<std::vector<std::byte>>
CodecCatalog::Encode(CodecIdentity writer, const CodecRecord& record, const CodecLimits& limits) const {
    Budget budget(limits);
    return NCodecInternal::Run(budget, [&] { return EncodeRecord(Resolve(writer, budget), record, budget, {}); });
}

CodecResult<CodecRecord>
CodecCatalog::Decode(CodecIdentity writer, std::span<const std::byte> bytes, const CodecLimits& limits) const {
    Budget budget(limits);
    return NCodecInternal::Run(budget, [&] { return DecodeRecord(Resolve(writer, budget), bytes, budget); });
}

CodecResult<CodecProjection> CodecCatalog::Project(CodecIdentity writer,
                                                   CodecIdentity reader,
                                                   std::span<const std::byte> bytes,
                                                   const CodecLimits& limits) const {
    Budget budget(limits);
    return NCodecInternal::Run(budget, [&] {
        const CodecSchema& source = Resolve(writer, budget);
        const CodecSchema& target = Resolve(reader, budget);
        if (!CanProject(writer.Key, reader.Key)) {
            CheckProjection(source, target, budget);
            budget.Fail(ECodecError::PROJECTION);
        }
        CodecRecord decoded = DecodeRecord(source, bytes, budget);
        const auto opaqueCount = static_cast<std::size_t>(std::ranges::count_if(decoded, [&](const RecordField& item) {
            return FindField(target, item.Id) == nullptr;
        }));
        budget.Allocate(decoded.size(), sizeof(RecordField));
        CodecRecord opaque;
        CodecRecord visible;
        opaque.reserve(opaqueCount);
        visible.reserve(decoded.size() - opaqueCount);
        for (RecordField& item: decoded) {
            (FindField(target, item.Id) == nullptr ? opaque : visible).push_back(std::move(item));
        }
        return CodecProjection(writer, reader, std::move(visible), std::move(opaque));
    });
}

CodecResult<std::vector<std::byte>>
CodecCatalog::Reencode(const CodecProjection& projection, const CodecRecord& edited, const CodecLimits& limits) const {
    Budget budget(limits);
    return NCodecInternal::Run(budget, [&] {
        const CodecSchema& source = Resolve(projection.GetWriter(), budget);
        const CodecSchema& target = Resolve(projection.GetReader(), budget);
        SetContext(budget, target.Key);
        if (!CanProject(source.Key, target.Key)) {
            budget.Fail(ECodecError::PROJECTION);
        }
        budget.Elements(edited.size());
        for (const RecordField& item: edited) {
            if (FindField(target, item.Id) == nullptr || FindField(source, item.Id) == nullptr) {
                budget.Context.Property = item.Id;
                budget.Fail(ECodecError::PROJECTION);
            }
        }
        return EncodeRecord(source, edited, budget, projection.m_opaque);
    });
}

namespace {

std::uint64_t Hash(std::uint64_t hash, std::span<const std::byte> bytes) {
    for (const std::byte byte: bytes) {
        hash = (hash ^ std::to_integer<std::uint64_t>(byte)) * 1099511628211ULL;
    }
    return hash;
}

std::uint64_t HashInteger(std::uint64_t hash, std::uint64_t number) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        hash = (hash ^ static_cast<std::uint8_t>(number >> shift)) * 1099511628211ULL;
    }
    return hash;
}

} // namespace

CodecResult<CodecCatalog> CodecCatalog::Create(const TypeRegistry& metadata,
                                               std::vector<CodecSchema> schemas,
                                               std::vector<CodecProjectionRule> projections,
                                               std::vector<CodecMigrationStep> migrations,
                                               const CodecLimits& limits) {
    Budget budget(limits);
    return NCodecInternal::Run(budget, [&] {
        if (!metadata.IsFrozen()) {
            budget.Fail(ECodecError::INVALID_SCHEMA);
        }
        budget.Elements(schemas.size());
        budget.Elements(projections.size());
        budget.Elements(migrations.size());
        budget.Allocate(schemas.size(), sizeof(Entry));
        CodecCatalog catalog;
        catalog.m_entries.reserve(schemas.size());
        std::ranges::sort(schemas, {}, [](const CodecSchema& schema) { return KeyOrder(schema.Key); });
        for (CodecSchema& schema: schemas) {
            SetContext(budget, schema.Key);
            if (!schema.Key.Type.IsValid() || schema.Key.Version == 0) {
                budget.Fail(ECodecError::INVALID_SCHEMA);
            }
            if (!catalog.m_entries.empty() && catalog.m_entries.back().Schema.Key == schema.Key) {
                budget.Fail(ECodecError::DUPLICATE);
            }
            budget.Elements(schema.Fields.size());
            std::ranges::sort(schema.Fields, {}, [](const CodecField& field) { return field.Id.Value; });
            PropertyId lastId;
            for (CodecField& field: schema.Fields) {
                budget.Context.Property = field.Id;
                if (field.Id.Value == 0 ||
                    (field.Presence != ECodecPresence::REQUIRED && field.Presence != ECodecPresence::OPTIONAL) ||
                    (field.Absence != ECodecAbsence::PRESERVE && field.Absence != ECodecAbsence::USE_DEFAULT) ||
                    (field.Absence == ECodecAbsence::USE_DEFAULT &&
                     (field.Presence != ECodecPresence::OPTIONAL || !field.Default))) {
                    budget.Fail(ECodecError::INVALID_SCHEMA);
                }
                if (field.Id == lastId) {
                    budget.Fail(ECodecError::DUPLICATE);
                }
                lastId = field.Id;
                ValidateDeclaration(field.Shape, budget, 0);
                ValidateRules(field, budget);
            }
            if (const auto type = metadata.Find(schema.Key.Type)) {
                const std::uint32_t currentVersion = type->GetSchemaVersion();
                if (schema.Legacy && schema.Key.Version >= currentVersion) {
                    SetContext(budget, schema.Key);
                    budget.Fail(ECodecError::SCHEMA_MISMATCH);
                }
                if (schema.Key.Version == currentVersion) {
                    MatchMetadata(schema, *type, metadata, budget);
                }
            }
            catalog.m_entries.push_back({std::move(schema)});
        }
        for (const Entry& entry: catalog.m_entries) {
            for (const CodecField& field: entry.Schema.Fields) {
                SetContext(budget, entry.Schema.Key, field.Id);
                const CodecShape& leaf = Leaf(field.Shape);
                if (leaf.Kind == ECodecKind::STRUCT && catalog.Find(leaf.Reference) == nullptr) {
                    budget.Fail(ECodecError::UNKNOWN_SCHEMA);
                }
            }
        }

        constexpr std::string_view domain = "GraphicsEngine.CodecSchema.v1";
        const std::uint64_t seed = Hash(14695981039346656037ULL, std::as_bytes(std::span(domain)));
        budget.Allocate(schemas.size(), sizeof(std::uint64_t));
        std::vector<std::uint64_t> localHashes;
        localHashes.reserve(schemas.size());
        for (Entry& entry: catalog.m_entries) {
            for (CodecField& field: entry.Schema.Fields) {
                if (field.Default) {
                    SetContext(budget, entry.Schema.Key, field.Id);
                    const std::vector<std::byte> encoded = NCodecInternal::Write(budget, [&field](Writer& writer) {
                        writer.Value(*field.Default, 0);
                    });
                    Reader reader(budget, encoded);
                    CodecValue canonicalDefault = reader.Value(0);
                    reader.Finish();
                    catalog.ValidateShape(field, field.Shape, canonicalDefault, budget, 0);
                    field.Default = std::move(canonicalDefault);
                }
            }
            const std::vector<std::byte> canonical =
                    NCodecInternal::Write(budget, [&](Writer& writer) { WriteSchema(writer, entry.Schema, budget); });
            localHashes.push_back(Hash(seed, canonical));
        }

        // Hash the reachable definitions in key order. A visited table supports recursive schemas.
        budget.Allocate(schemas.size(), 2 * sizeof(std::size_t));
        std::vector<std::size_t> pending;
        pending.reserve(schemas.size());
        std::vector<std::size_t> visited(schemas.size());
        for (std::size_t root = 0; root < catalog.m_entries.size(); ++root) {
            pending.clear();
            pending.push_back(root);
            visited[root] = root + 1;
            for (std::size_t next = 0; next < pending.size(); ++next) {
                const Entry& entry = catalog.m_entries[pending[next]];
                for (const CodecField& field: entry.Schema.Fields) {
                    budget.Value(0);
                    const CodecShape& leaf = Leaf(field.Shape);
                    if (leaf.Kind == ECodecKind::STRUCT) {
                        const auto index =
                                static_cast<std::size_t>(catalog.Find(leaf.Reference) - catalog.m_entries.data());
                        if (visited[index] != root + 1) {
                            visited[index] = root + 1;
                            pending.push_back(index);
                        }
                    }
                }
            }
            std::ranges::sort(pending);
            std::uint64_t hash = HashInteger(seed, localHashes[root]);
            for (const std::size_t index: pending) {
                hash = HashInteger(hash, localHashes[index]);
            }
            catalog.m_entries[root].Fingerprint = hash;
        }
        std::ranges::sort(projections, {}, [](const CodecProjectionRule& rule) {
            return std::tuple{KeyOrder(rule.Writer), KeyOrder(rule.Reader)};
        });
        for (std::size_t index = 0; index < projections.size(); ++index) {
            const CodecProjectionRule& rule = projections[index];
            SetContext(budget, rule.Writer);
            const Entry* writer = catalog.Find(rule.Writer);
            const Entry* reader = catalog.Find(rule.Reader);
            if (writer == nullptr || reader == nullptr) {
                budget.Fail(ECodecError::UNKNOWN_SCHEMA);
            }
            if (index != 0 && rule.Writer == projections[index - 1].Writer &&
                rule.Reader == projections[index - 1].Reader) {
                budget.Fail(ECodecError::DUPLICATE);
            }
            CheckProjection(writer->Schema, reader->Schema, budget);
        }
        std::ranges::sort(migrations, {}, [](const CodecMigrationStep& step) { return KeyOrder(step.From); });
        for (std::size_t index = 0; index < migrations.size(); ++index) {
            const CodecMigrationStep& step = migrations[index];
            SetContext(budget, step.From);
            if (step.From.Type != step.To.Type || step.To.Version <= step.From.Version ||
                step.To.Version - step.From.Version != 1 || step.Apply == nullptr) {
                budget.Fail(ECodecError::INVALID_SCHEMA);
            }
            if (catalog.Find(step.From) == nullptr || catalog.Find(step.To) == nullptr) {
                budget.Fail(ECodecError::UNKNOWN_SCHEMA);
            }
            if (index != 0 && step.From == migrations[index - 1].From) {
                budget.Fail(ECodecError::DUPLICATE);
            }
        }
        catalog.m_projections = std::move(projections);
        catalog.m_migrations = std::move(migrations);
        return catalog;
    });
}

CodecMigration::CodecMigration(const CodecCatalog& catalog,
                               const CodecRecord& input,
                               const CodecSchema& target,
                               Budget& budget)
    : m_catalog(catalog)
    , m_input(input)
    , m_target(target)
    , m_budget(budget) {
    budget.Elements(target.Fields.size());
    budget.Allocate(target.Fields.size(), sizeof(RecordField));
    m_output.reserve(target.Fields.size());
}

const CodecRecord& CodecMigration::GetInput() const noexcept {
    return m_input;
}

CodecResult<void> CodecMigration::Set(PropertyId id, const CodecValue& value) {
    if (m_error) {
        return std::unexpected(*m_error);
    }
    const CodecResult<void> result = NCodecInternal::Run(m_budget, [&] {
        SetContext(m_budget, m_target.Key, id);
        const CodecField* field = FindField(m_target, id);
        if (field == nullptr) {
            m_budget.Fail(ECodecError::SCHEMA_MISMATCH);
        }
        const auto position =
                std::ranges::lower_bound(m_output, id.Value, {}, [](const RecordField& item) { return item.Id.Value; });
        if (position != m_output.end() && position->Id == id) {
            m_budget.Fail(ECodecError::DUPLICATE);
        }
        const std::vector<std::byte> bytes =
                NCodecInternal::Write(m_budget, [&value](Writer& writer) { writer.Value(value, 0); });
        const std::size_t header = m_target.Legacy ? 12 : 13;
        if (bytes.size() > std::numeric_limits<std::size_t>::max() - header - m_size) {
            m_budget.Fail(ECodecError::LIMIT);
        }
        m_budget.Bytes(m_size + header + bytes.size());
        m_catalog.ValidateShape(*field, field->Shape, value, m_budget, 0);
        Reader reader(m_budget, bytes);
        CodecValue staged = reader.Value(0);
        reader.Finish();
        m_output.emplace(position, id, std::move(staged));
        m_size += header + bytes.size();
    });
    if (!result) {
        m_error = result.error();
    }
    return result;
}

CodecResult<CodecRecord> CodecCatalog::Migrate(CodecIdentity writer,
                                               CodecIdentity target,
                                               std::span<const std::byte> bytes,
                                               const CodecLimits& limits) const {
    Budget budget(limits);
    return NCodecInternal::Run(budget, [&] {
        const CodecSchema& source = Resolve(writer, budget);
        const CodecSchema& destination = Resolve(target, budget);
        SetContext(budget, writer.Key);
        if (writer.Key.Type != target.Key.Type || writer.Key.Version > target.Key.Version) {
            budget.Fail(ECodecError::MISSING_MIGRATION);
        }
        if (target.Key.Version - writer.Key.Version > limits.MaxMigrationSteps) {
            budget.Fail(ECodecError::LIMIT);
        }
        CodecRecord staged = DecodeRecord(source, bytes, budget);
        for (CodecSchemaKey key = source.Key; key != destination.Key; ++key.Version) {
            SetContext(budget, key);
            const auto step =
                    std::ranges::lower_bound(m_migrations, KeyOrder(key), {}, [](const CodecMigrationStep& item) {
                        return KeyOrder(item.From);
                    });
            if (step == m_migrations.end() || step->From != key) {
                budget.Fail(ECodecError::MISSING_MIGRATION);
            }
            const CodecSchema& next = Find(step->To)->Schema;
            SetContext(budget, next.Key);
            CodecMigration migration(*this, staged, next, budget);
            CodecResult<void> result;
            try {
                result = step->Apply(migration);
            } catch (const std::bad_alloc&) {
                throw;
            } catch (...) {
                budget.Fail(ECodecError::MIGRATION_FAILED);
            }
            if (migration.m_error) {
                budget.Context = *migration.m_error;
                budget.Fail(migration.m_error->Code);
            }
            if (!result) {
                SetContext(budget, next.Key, result.error().Property);
                budget.Fail(ECodecError::MIGRATION_FAILED);
            }
            ValidateRecord(next, migration.m_output, budget, 0);
            budget.Bytes(migration.m_size);
            staged = std::move(migration.m_output);
        }
        return staged;
    });
}

} // namespace NCommon
