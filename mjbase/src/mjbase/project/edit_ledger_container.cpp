#include "edit_ledger.hpp"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mjbase/utf8_text.hpp"

namespace mjbase::project {

ca::str::Utf8String overlaySectionName(ca::u64 txn, ca::u32 seq)
{
    return copyOf(std::string(kOverlaySectionPrefix) + std::to_string(txn) + "-" +
                  std::to_string(seq));
}

ca::str::Utf8String copyLedgerText(std::string_view text)
{
    return ca::str::Utf8String::from_data(reinterpret_cast<const ca::u8*>(text.data()),
                                          text.size());
}

void ContainerDigestBuilder::feed(const ca::u8* data, ca::usize size)
{
    if (size > 0) digest_.add(data, static_cast<std::size_t>(size));
}

void ContainerDigestBuilder::feedLength(ca::usize value)
{
    const auto wide = static_cast<ca::u64>(value);
    for (ca::usize index = 0; index < sizeof(wide); ++index) {
        const auto byte = static_cast<ca::u8>((wide >> (index * 8U)) & 0xffU);
        feed(&byte, 1);
    }
}

void ContainerDigestBuilder::add(std::string_view uri, const ca::u8* payload,
                                 ca::usize payloadSize)
{
    feedLength(uri.size());
    feed(reinterpret_cast<const ca::u8*>(uri.data()), uri.size());
    feedLength(payloadSize);
    feed(payload, payloadSize);
    ++entries_;
}

ca::str::Utf8String ContainerDigestBuilder::finish()
{
    std::string hex = digest_.get_hash();
    for (char& c : hex) {
        if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    }
    return copyOf("sha256:" + hex);
}

std::vector<ca::u8> serializeContainerEntries(
    const std::vector<std::pair<ca::str::Utf8String, std::vector<ca::u8>>>& sortedEntries)
{
    // canonical 字节流：len(uri, u64 LE) + uri + len(payload, u64 LE) + payload
    // 逐项拼接（与 ContainerDigestBuilder 同一拼接规则——digest 对本字节序列
    // 求 SHA-256，基线 section 落盘字节即本序列）。载荷字节任意，序列是二进制
    // 而非 UTF-8 文本，返回字节向量。
    std::string body;
    auto        feedBytes = [&body](const ca::u8* data, ca::usize size) {
        body.append(reinterpret_cast<const char*>(data), size);
    };
    auto feedLength = [&body](ca::usize value) {
        const auto wide = static_cast<ca::u64>(value);
        for (ca::usize index = 0; index < sizeof(wide); ++index) {
            const auto byte = static_cast<ca::u8>((wide >> (index * 8U)) & 0xffU);
            body.push_back(static_cast<char>(byte));
        }
    };
    for (const auto& [uri, payload] : sortedEntries) {
        feedLength(uri.byte_length());
        feedBytes(uri.data(), uri.byte_length());
        feedLength(payload.size());
        feedBytes(payload.data(), payload.size());
    }
    return std::vector<ca::u8>(reinterpret_cast<const ca::u8*>(body.data()),
                               reinterpret_cast<const ca::u8*>(body.data()) + body.size());
}

ca::Result<void, ProjectStoreError> forEachContainerEntry(
    const ca::u8* data, ca::usize size,
    const std::function<bool(std::string_view uri, const ca::u8* payload,
                             ca::usize payloadSize)>& visitor)
{
    ca::usize cursor = 0;
    auto readLength = [&](ca::usize* out) -> bool {
        if (cursor + sizeof(ca::u64) > size) return false;
        ca::u64 wide = 0;
        for (ca::usize index = 0; index < sizeof(wide); ++index) {
            wide |= static_cast<ca::u64>(data[cursor + index]) << (index * 8U);
        }
        cursor += sizeof(wide);
        *out = static_cast<ca::usize>(wide);
        return true;
    };
    while (cursor < size) {
        ca::usize uriLength = 0;
        ca::usize payloadLength = 0;
        if (!readLength(&uriLength) || cursor + uriLength > size) {
            return ca::Err(ProjectStoreDiag::make(ProjectStoreErrorKind::Section,
                                     "canonical container bytes are truncated (uri header)"));
        }
        const std::string uri(reinterpret_cast<const char*>(data) + cursor, uriLength);
        cursor += uriLength;
        if (!readLength(&payloadLength) || cursor + payloadLength > size) {
            return ca::Err(ProjectStoreDiag::make(ProjectStoreErrorKind::Section,
                                     "canonical container bytes are truncated (payload header)"));
        }
        const ca::u8* payload = data + cursor;
        cursor += payloadLength;
        if (!visitor(uri, payload, payloadLength)) return ca::Ok();
    }
    return ca::Ok();
}

ca::Result<bool, ProjectStoreError> findContainerEntry(const ca::u8* data, ca::usize size,
                                                       std::string_view             uri,
                                                       std::vector<ca::u8>& payload)
{
    bool found = false;
    auto visitor = [&](std::string_view entryUri, const ca::u8* data2, ca::usize payloadSize) {
        if (entryUri == uri) {
            payload.assign(data2, data2 + payloadSize);
            found = true;
            return false;
        }
        return true;
    };
    auto scanned = forEachContainerEntry(data, size, visitor);
    if (scanned.is_err()) return ca::Err(std::move(scanned).unwrap_err());
    return ca::Ok(found);
}

}   // namespace mjbase::project
