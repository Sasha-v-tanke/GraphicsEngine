#include "value_codec.h"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>

#include <GraphicsEngine/lib/common/codec_io.h>

namespace NCommon {

ECodecKind CodecValue::GetKind() const noexcept {
    return static_cast<ECodecKind>(Data.index() + 1);
}

bool CodecValue::operator==(const CodecValue&) const = default;
bool CodecValue::Array::operator==(const Array&) const = default;

namespace NCodecInternal {

namespace {

constexpr std::size_t HARD_DEPTH_LIMIT = 64;

static_assert(CHAR_BIT == 8 && std::numeric_limits<double>::is_iec559);

bool IsUtf8(std::span<const std::byte> bytes) {
    for (std::size_t index = 0; index < bytes.size();) {
        const unsigned lead = std::to_integer<unsigned>(bytes[index++]);
        if (lead <= 0x7f) {
            continue;
        }
        if (lead < 0xc2 || lead > 0xf4) {
            return false;
        }
        const unsigned count = lead <= 0xdf ? 1U : (lead <= 0xef ? 2U : 3U);
        if (count > bytes.size() - index) {
            return false;
        }
        unsigned codePoint = lead & (0x7fU >> (count + 1U));
        for (unsigned offset = 0; offset < count; ++offset) {
            const unsigned next = std::to_integer<unsigned>(bytes[index++]);
            if ((next & 0xc0U) != 0x80U) {
                return false;
            }
            codePoint = (codePoint << 6U) | (next & 0x3fU);
        }
        constexpr unsigned minimum[] = {0, 0x80, 0x800, 0x10000};
        if (codePoint < minimum[count] || codePoint > 0x10ffff || (codePoint >= 0xd800 && codePoint <= 0xdfff)) {
            return false;
        }
    }
    return true;
}

template<typename Items, typename Key>
std::vector<const typename Items::value_type*> Sort(const Items& items, Key key, Budget& budget) {
    using Item = typename Items::value_type;
    budget.Elements(items.size());
    budget.Allocate(items.size(), sizeof(const Item*));
    std::vector<const Item*> sorted;
    sorted.reserve(items.size());
    for (const Item& item: items) {
        sorted.push_back(&item);
    }
    std::ranges::sort(sorted, {}, [&key](const Item* item) { return key(*item); });
    if (std::ranges::adjacent_find(sorted, {}, [&key](const Item* item) { return key(*item); }) != sorted.end()) {
        budget.Fail(ECodecError::DUPLICATE);
    }
    return sorted;
}

} // namespace

Budget::Budget(const CodecLimits& limits)
    : Limits(limits) {
}

void Budget::Fail(ECodecError error) const {
    throw CodecError{error, Context.Type, Context.Property, Context.Version, Context.Offset};
}

void Budget::Allocate(std::size_t count, std::size_t itemSize) {
    if (itemSize != 0 && count > (Limits.MaxAllocation - Allocated) / itemSize) {
        Fail(ECodecError::LIMIT);
    }
    Allocated += count * itemSize;
}

void Budget::Value(std::size_t depth) {
    Depth(depth);
    if (Nodes == Limits.MaxNodes) {
        Fail(ECodecError::LIMIT);
    }
    ++Nodes;
}

void Budget::Depth(std::size_t depth) const {
    if (depth > std::min(HARD_DEPTH_LIMIT, Limits.MaxDepth)) {
        Fail(ECodecError::LIMIT);
    }
}

void Budget::Elements(std::size_t count) const {
    if (count > Limits.MaxElements || count > std::numeric_limits<std::uint32_t>::max()) {
        Fail(ECodecError::LIMIT);
    }
}

void Budget::Bytes(std::size_t count) const {
    if (count > Limits.MaxBytes || count > std::numeric_limits<std::uint32_t>::max()) {
        Fail(ECodecError::LIMIT);
    }
}

Writer::Writer(Budget& budget, std::span<std::byte> output)
    : m_budget(budget)
    , m_output(output) {
}

void Writer::Grow(std::size_t count) {
    m_budget.Context.Offset = m_size;
    if (count > std::min<std::size_t>(m_budget.Limits.MaxBytes, std::numeric_limits<std::uint32_t>::max()) - m_size ||
        (!m_output.empty() && count > m_output.size() - m_size)) {
        m_budget.Fail(ECodecError::LIMIT);
    }
    m_size += count;
}

void Writer::Number(std::uint64_t number, std::size_t width) {
    const std::size_t start = m_size;
    Grow(width);
    StoreNumber(start, number, width);
}

void Writer::StoreNumber(std::size_t start, std::uint64_t number, std::size_t width) {
    if (!m_output.empty()) {
        for (std::size_t index = 0; index < width; ++index) {
            m_output[start + index] = static_cast<std::byte>(number >> (index * 8));
        }
    }
}

void Writer::Bytes(std::span<const std::byte> bytes) {
    const std::size_t start = m_size;
    Grow(bytes.size());
    if (!m_output.empty()) {
        std::ranges::copy(bytes, m_output.subspan(start).begin());
    }
}

void Writer::String(const std::string& value) {
    const std::span<const std::byte> bytes = std::as_bytes(std::span(value));
    m_budget.Bytes(bytes.size());
    if (!IsUtf8(bytes)) {
        m_budget.Fail(ECodecError::INVALID_UTF8);
    }
    Number(bytes.size(), 4);
    Bytes(bytes);
}

void Writer::Value(const CodecValue& value, std::size_t depth) {
    m_budget.Value(depth);
    Number(static_cast<std::uint8_t>(value.GetKind()), 1);
    switch (value.GetKind()) {
    case ECodecKind::BOOLEAN:
        Number(std::get<bool>(value.Data), 1);
        return;
    case ECodecKind::SIGNED_INTEGER:
        Number(std::bit_cast<std::uint64_t>(std::get<std::int64_t>(value.Data)), 8);
        return;
    case ECodecKind::UNSIGNED_INTEGER:
        Number(std::get<std::uint64_t>(value.Data), 8);
        return;
    case ECodecKind::FLOAT: {
        const double number = std::get<double>(value.Data);
        if (!std::isfinite(number)) {
            m_budget.Fail(ECodecError::INVALID_VALUE);
        }
        Number(std::bit_cast<std::uint64_t>(number == 0.0 ? 0.0 : number), 8);
        return;
    }
    case ECodecKind::STRING:
        String(std::get<std::string>(value.Data));
        return;
    case ECodecKind::VECTOR:
    case ECodecKind::ARRAY: {
        const CodecValue::Vector& items = value.GetKind() == ECodecKind::VECTOR
                                                ? std::get<CodecValue::Vector>(value.Data)
                                                : std::get<CodecValue::Array>(value.Data).Elements;
        m_budget.Elements(items.size());
        Number(items.size(), 4);
        for (const CodecValue& item: items) {
            Value(item, depth + 1);
        }
        return;
    }
    case ECodecKind::MAP: {
        const auto items = Sort(
                std::get<CodecValue::Map>(value.Data),
                [](const CodecValue::MapEntry& item) { return std::string_view(item.Key); },
                m_budget);
        Number(items.size(), 4);
        for (const CodecValue::MapEntry* item: items) {
            String(item->Key);
            Value(item->Value, depth + 1);
        }
        return;
    }
    case ECodecKind::STRUCT: {
        const auto items = Sort(
                std::get<CodecValue::Struct>(value.Data),
                [](const CodecValue::StructEntry& item) { return item.Id.Value; },
                m_budget);
        Number(items.size(), 4);
        const PropertyId parent = m_budget.Context.Property;
        for (const CodecValue::StructEntry* item: items) {
            if (parent.Value == 0) {
                m_budget.Context.Property = item->Id;
            }
            if (item->Id.Value == 0) {
                m_budget.Fail(ECodecError::INVALID_VALUE);
            }
            Number(item->Id.Value, 8);
            Value(item->Value, depth + 1);
        }
        m_budget.Context.Property = parent;
        return;
    }
    }
    m_budget.Fail(ECodecError::INVALID_VALUE);
}

void Writer::SizedValue(const CodecValue& value) {
    const std::size_t sizeOffset = m_size;
    Number(0, 4);
    const std::size_t start = m_size;
    Value(value, 0);
    StoreNumber(sizeOffset, m_size - start, 4);
}

std::size_t Writer::GetSize() const noexcept {
    return m_size;
}

Reader::Reader(Budget& budget, std::span<const std::byte> bytes, std::size_t offset)
    : m_budget(budget)
    , m_bytes(bytes)
    , m_offset(offset) {
    m_budget.Bytes(bytes.size());
}

std::span<const std::byte> Reader::Bytes(std::size_t size) {
    m_budget.Context.Offset = m_offset;
    if (size > m_bytes.size()) {
        m_budget.Fail(ECodecError::MALFORMED);
    }
    const std::span<const std::byte> bytes = m_bytes.first(size);
    m_bytes = m_bytes.subspan(size);
    m_offset += size;
    return bytes;
}

std::uint64_t Reader::Number(std::size_t width) {
    std::uint64_t number = 0;
    unsigned shift = 0;
    for (const std::byte byte: Bytes(width)) {
        number |= std::to_integer<std::uint64_t>(byte) << shift;
        shift += 8;
    }
    return number;
}

std::size_t Reader::Count(std::size_t minItemSize, std::size_t storageSize) {
    const std::size_t count = static_cast<std::size_t>(Number(4));
    m_budget.Elements(count);
    if (count > m_bytes.size() / minItemSize) {
        m_budget.Fail(ECodecError::MALFORMED);
    }
    if (count > m_budget.Limits.MaxNodes - m_budget.Nodes) {
        m_budget.Fail(ECodecError::LIMIT);
    }
    m_budget.Allocate(count, storageSize);
    return count;
}

std::string Reader::String() {
    const std::span<const std::byte> bytes = Bytes(static_cast<std::size_t>(Number(4)));
    if (!IsUtf8(bytes)) {
        m_budget.Fail(ECodecError::INVALID_UTF8);
    }
    m_budget.Allocate(bytes.size() + 1, 1);
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

CodecValue::Vector Reader::Sequence(std::size_t depth) {
    const std::size_t count = Count(2, sizeof(CodecValue));
    CodecValue::Vector items;
    items.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        items.push_back(Value(depth + 1));
    }
    return items;
}

CodecValue Reader::Value(std::size_t depth) {
    m_budget.Value(depth);
    switch (static_cast<ECodecKind>(Number(1))) {
    case ECodecKind::BOOLEAN: {
        const std::uint64_t number = Number(1);
        if (number > 1) {
            m_budget.Fail(ECodecError::MALFORMED);
        }
        return {.Data = number != 0};
    }
    case ECodecKind::SIGNED_INTEGER:
        return {.Data = std::bit_cast<std::int64_t>(Number(8))};
    case ECodecKind::UNSIGNED_INTEGER:
        return {.Data = Number(8)};
    case ECodecKind::FLOAT: {
        const double number = std::bit_cast<double>(Number(8));
        if (!std::isfinite(number) || (number == 0.0 && std::signbit(number))) {
            m_budget.Fail(ECodecError::MALFORMED);
        }
        return {.Data = number};
    }
    case ECodecKind::STRING:
        return {.Data = String()};
    case ECodecKind::VECTOR:
        return {.Data = Sequence(depth)};
    case ECodecKind::ARRAY:
        return {.Data = CodecValue::Array{Sequence(depth)}};
    case ECodecKind::MAP: {
        CodecValue::Map items;
        const std::size_t count = Count(6, sizeof(CodecValue::Map::value_type));
        items.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            std::string key = String();
            if (!items.empty() && key <= items.back().Key) {
                m_budget.Fail(key == items.back().Key ? ECodecError::DUPLICATE : ECodecError::MALFORMED);
            }
            items.emplace_back(std::move(key), Value(depth + 1));
        }
        return {.Data = std::move(items)};
    }
    case ECodecKind::STRUCT: {
        CodecValue::Struct items;
        const std::size_t count = Count(10, sizeof(CodecValue::Struct::value_type));
        items.reserve(count);
        const PropertyId parent = m_budget.Context.Property;
        for (std::size_t index = 0; index < count; ++index) {
            const PropertyId id{Number(8)};
            if (parent.Value == 0) {
                m_budget.Context.Property = id;
            }
            if (id.Value == 0 || (!items.empty() && id.Value <= items.back().Id.Value)) {
                m_budget.Fail(!items.empty() && id == items.back().Id ? ECodecError::DUPLICATE
                                                                      : ECodecError::MALFORMED);
            }
            items.emplace_back(id, Value(depth + 1));
        }
        m_budget.Context.Property = parent;
        return {.Data = std::move(items)};
    }
    }
    m_budget.Fail(ECodecError::MALFORMED);
}

std::size_t Reader::GetOffset() const noexcept {
    return m_offset;
}

void Reader::Finish() const {
    if (!m_bytes.empty()) {
        m_budget.Context.Offset = m_offset;
        m_budget.Fail(ECodecError::MALFORMED);
    }
}

} // namespace NCodecInternal

CodecResult<std::vector<std::byte>> EncodeCodecValue(const CodecValue& value, const CodecLimits& limits) {
    NCodecInternal::Budget budget(limits);
    return NCodecInternal::Run(budget, [&] {
        return NCodecInternal::Write(budget, [&value](NCodecInternal::Writer& writer) { writer.Value(value, 0); });
    });
}

CodecResult<CodecValue> DecodeCodecValue(std::span<const std::byte> bytes, const CodecLimits& limits) {
    NCodecInternal::Budget budget(limits);
    return NCodecInternal::Run(budget, [&] {
        NCodecInternal::Reader reader(budget, bytes);
        CodecValue value = reader.Value(0);
        reader.Finish();
        return value;
    });
}

} // namespace NCommon
