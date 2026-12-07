#include "router/sni.hpp"

namespace l4route::router {

namespace {

inline uint16_t read_u16_be(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

bool is_valid_utf8(const uint8_t* data, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t b = data[i];
        if (b <= 0x7F) {
            ++i;
        } else if ((b & 0xE0) == 0xC0) {
            if (i + 1 >= len || (data[i + 1] & 0xC0) != 0x80 || b < 0xC2) return false;
            i += 2;
        } else if ((b & 0xF0) == 0xE0) {
            if (i + 2 >= len || (data[i + 1] & 0xC0) != 0x80 || (data[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
        } else if ((b & 0xF8) == 0xF0) {
            if (i + 3 >= len || (data[i + 1] & 0xC0) != 0x80 ||
                (data[i + 2] & 0xC0) != 0x80 || (data[i + 3] & 0xC0) != 0x80) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::optional<std::string> parse_sni_data(const uint8_t* data, size_t len) {
    if (len < 5) return std::nullopt;
    size_t list_len = read_u16_be(data);
    if (len < 2 + list_len) return std::nullopt;

    uint8_t name_type = data[2];
    if (name_type != 0x00) return std::nullopt;

    size_t name_len = read_u16_be(data + 3);
    if (len < 5 + name_len) return std::nullopt;

    if (!is_valid_utf8(data + 5, name_len)) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(data + 5), name_len);
}

} // namespace

bool matches_wildcard(const std::string& pattern, const std::string& hostname) {
    if (pattern.size() >= 2 && pattern[0] == '*' && pattern[1] == '.') {
        std::string suffix = pattern.substr(2);
        if (hostname.size() > suffix.size() &&
            hostname.compare(hostname.size() - suffix.size(), suffix.size(), suffix) == 0 &&
            hostname[hostname.size() - suffix.size() - 1] == '.') {
            return true;
        }
    }
    return false;
}

std::optional<std::string> SniRouter::resolve(uint16_t,
                                              const std::optional<std::string>& sni_hostname) const {
    if (!sni_hostname.has_value()) return std::nullopt;
    const std::string& hostname = *sni_hostname;

    auto exact = rules_.find(hostname);
    if (exact != rules_.end()) {
        return exact->second;
    }

    for (const auto& [pattern, service] : rules_) {
        if (matches_wildcard(pattern, hostname)) {
            return service;
        }
    }
    return std::nullopt;
}

std::optional<std::string> parse_sni_extension(const uint8_t* data, size_t len) {
    if (!data || len < 44) return std::nullopt;
    if (data[0] != 0x16) return std::nullopt; // Handshake
    if (data[5] != 0x01) return std::nullopt; // ClientHello

    size_t session_id_len = data[43];
    size_t offset = 44 + session_id_len;

    if (offset + 2 > len) return std::nullopt;
    size_t cipher_suites_len = read_u16_be(data + offset);
    offset += 2 + cipher_suites_len;

    if (offset + 1 > len) return std::nullopt;
    size_t compression_len = data[offset];
    offset += 1 + compression_len;

    if (offset + 2 > len) return std::nullopt;
    size_t extensions_len = read_u16_be(data + offset);
    offset += 2;

    size_t extensions_end = offset + extensions_len;
    while (offset + 4 <= extensions_end && offset + 4 <= len) {
        uint16_t ext_type = read_u16_be(data + offset);
        size_t ext_len = read_u16_be(data + offset + 2);
        offset += 4;

        if (offset + ext_len > len) break;

        if (ext_type == 0x0000) {
            return parse_sni_data(data + offset, ext_len);
        }
        offset += ext_len;
    }
    return std::nullopt;
}

} // namespace l4route::router
