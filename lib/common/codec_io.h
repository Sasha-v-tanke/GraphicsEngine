#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include <GraphicsEngine/lib/common/value_codec.h>

namespace NCommon::NCodecInternal {

// Internal failures unwind private staging. Public entry points translate them into CodecResult.
struct Budget {
    explicit Budget(const CodecLimits& limits);

    [[noreturn]] void Fail(ECodecError error) const;
    void Allocate(std::size_t count, std::size_t itemSize);
    void Value(std::size_t depth);
    void Depth(std::size_t depth) const;
    void Elements(std::size_t count) const;
    void Bytes(std::size_t count) const;

    const CodecLimits& Limits;
    CodecError Context = {ECodecError::INVALID_VALUE};
    std::size_t Allocated = 0;
    std::size_t Nodes = 0;
};

class Writer final {
public:
    explicit Writer(Budget& budget, std::span<std::byte> output = {});

    void Number(std::uint64_t number, std::size_t width);
    void Bytes(std::span<const std::byte> bytes);
    void Value(const CodecValue& value, std::size_t depth);
    void SizedValue(const CodecValue& value);
    [[nodiscard]] std::size_t GetSize() const noexcept;

private:
    void Grow(std::size_t count);
    void StoreNumber(std::size_t start, std::uint64_t number, std::size_t width);
    void String(const std::string& value);

private:
    Budget& m_budget;
    std::span<std::byte> m_output;
    std::size_t m_size = 0;
};

class Reader final {
public:
    Reader(Budget& budget, std::span<const std::byte> bytes, std::size_t offset = 0);

    [[nodiscard]] std::uint64_t Number(std::size_t width);
    [[nodiscard]] std::span<const std::byte> Bytes(std::size_t size);
    [[nodiscard]] CodecValue Value(std::size_t depth);
    [[nodiscard]] std::size_t Count(std::size_t minItemSize, std::size_t storageSize);
    [[nodiscard]] std::size_t GetOffset() const noexcept;
    void Finish() const;

private:
    [[nodiscard]] std::string String();
    [[nodiscard]] CodecValue::Vector Sequence(std::size_t depth);

private:
    Budget& m_budget;
    std::span<const std::byte> m_bytes;
    std::size_t m_offset;
};

template<typename Function>
std::vector<std::byte> Write(Budget& budget, const Function& function) {
    const std::size_t initialNodes = budget.Nodes;
    Writer measure(budget);
    function(measure);
    budget.Allocate(measure.GetSize(), 1);
    std::vector<std::byte> bytes(measure.GetSize());
    budget.Nodes = initialNodes;
    Writer writer(budget, bytes);
    function(writer);
    return bytes;
}

template<typename Function>
auto Run(Budget& budget, const Function& function) -> CodecResult<decltype(function())> {
    try {
        if constexpr (std::is_void_v<decltype(function())>) {
            function();
            return {};
        } else {
            return function();
        }
    } catch (const CodecError& error) {
        return std::unexpected(error);
    } catch (const std::length_error&) {
        CodecError error = budget.Context;
        error.Code = ECodecError::LIMIT;
        return std::unexpected(error);
    } catch (const std::bad_alloc&) {
        CodecError error = budget.Context;
        error.Code = ECodecError::ALLOCATION;
        return std::unexpected(error);
    }
}

} // namespace NCommon::NCodecInternal
