/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Raw URI component extraction for Spark parse_url
 */

#include "vectorization/functions/SparkParseUrl.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

namespace omniruntime::vectorization::spark_parse_url {
namespace {

using View = std::string_view;
using Component = std::optional<View>;

struct Uri {
    Component scheme;
    Component authority;
    Component userInfo;
    Component host;
    Component path;
    Component query;
    Component fragment;
};

bool IsAlpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool IsDigit(char c)
{
    return c >= '0' && c <= '9';
}

bool IsAlnum(char c)
{
    return IsAlpha(c) || IsDigit(c);
}

bool IsHex(char c)
{
    return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

struct Utf8Unit {
    size_t width;
    uint32_t codePoint;
    bool valid;
};

// Spark decodes UTF8String with Java's UTF-8 decoder before constructing the URI.
// Each malformed prefix becomes one replacement character.
Utf8Unit ReadUtf8(View bytes)
{
    const auto lead = static_cast<uint8_t>(bytes.front());
    if (lead < 0x80) {
        return {1, lead, true};
    }
    if (lead < 0xc2 || lead > 0xf4) {
        return {1, 0xfffd, false};
    }
    const size_t width = lead < 0xe0 ? 2 : (lead < 0xf0 ? 3 : 4);
    uint32_t codePoint = lead & (0x7fU >> width);
    for (size_t i = 1; i < width; ++i) {
        if (i == bytes.size()) {
            return {i, 0xfffd, false};
        }
        const auto next = static_cast<uint8_t>(bytes[i]);
        if ((next & 0xc0) != 0x80 ||
            (i == 1 && ((lead == 0xe0 && next < 0xa0) ||
                (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next > 0x8f)))) {
            return {i, 0xfffd, false};
        }
        codePoint = (codePoint << 6) | (next & 0x3f);
    }
    if (codePoint >= 0xd800 && codePoint <= 0xdfff) {
        return {width, 0xfffd, false};
    }
    return {width, codePoint, true};
}

View ReplaceMalformedUtf8(View bytes, std::string &storage)
{
    size_t copied = 0;
    for (size_t pos = 0; pos < bytes.size();) {
        auto unit = ReadUtf8(bytes.substr(pos));
        if (!unit.valid) {
            storage.append(bytes.substr(copied, pos - copied));
            storage.append("\xef\xbf\xbd");
            copied = pos + unit.width;
        }
        pos += unit.width;
    }
    if (copied == 0) {
        return bytes;
    }
    storage.append(bytes.substr(copied));
    return storage;
}

// JDK URI's non-ASCII "other" category excludes ISO controls and Unicode
// space characters. It does not decode percent escapes in a raw component.
bool IsVisibleUnicode(uint32_t cp)
{
    return cp > 0xa0 && cp != 0x1680 && !(cp >= 0x2000 && cp <= 0x200a) &&
        cp != 0x2028 && cp != 0x2029 && cp != 0x202f && cp != 0x205f && cp != 0x3000;
}

bool IsComponent(View value, View reserved)
{
    constexpr View marks = "-_.!~*'()";
    for (size_t i = 0; i < value.size();) {
        const char c = value[i];
        if (IsAlnum(c) || marks.find(c) != View::npos || reserved.find(c) != View::npos) {
            ++i;
        } else if (c == '%') {
            if (value.size() - i < 3 || !IsHex(value[i + 1]) || !IsHex(value[i + 2])) {
                return false;
            }
            i += 3;
        } else if (static_cast<uint8_t>(c) >= 0x80) {
            auto unit = ReadUtf8(value.substr(i));
            if (!IsVisibleUnicode(unit.codePoint)) {
                return false;
            }
            i += unit.width;
        } else {
            return false;
        }
    }
    return true;
}

bool IsDecimalWithin(View digits, uint32_t limit)
{
    uint32_t value = 0;
    for (char c : digits) {
        if (!IsDigit(c)) {
            return false;
        }
        auto digit = static_cast<uint32_t>(c - '0');
        if (value > (limit - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    return true;
}

bool IsIpv4(View address)
{
    for (int i = 0; i < 4; ++i) {
        auto dot = address.find('.');
        auto field = address.substr(0, dot);
        if (field.empty() || !IsDecimalWithin(field, 255) || ((dot == View::npos) != (i == 3))) {
            return false;
        }
        if (i != 3) {
            address.remove_prefix(dot + 1);
        }
    }
    return true;
}

bool CountIpv6Groups(View address, bool allowIpv4, unsigned &groups)
{
    if (address.empty()) {
        return true;
    }
    while (!address.empty()) {
        auto colon = address.find(':');
        auto group = address.substr(0, colon);
        if (group.empty()) {
            return false;
        }
        if (group.find('.') != View::npos) {
            if (!allowIpv4 || colon != View::npos || !IsIpv4(group)) {
                return false;
            }
            groups += 2;
        } else {
            if (group.size() > 4 || !std::all_of(group.begin(), group.end(), IsHex)) {
                return false;
            }
            ++groups;
        }
        if (groups > 8 || colon == View::npos) {
            return groups <= 8;
        }
        address.remove_prefix(colon + 1);
    }
    return false;
}

bool IsIpv6(View address, View extraScopeChars)
{
    auto percent = address.find('%');
    if (percent != View::npos) {
        auto scope = address.substr(percent + 1);
        if (scope.empty() || !std::all_of(scope.begin(), scope.end(),
            [extraScopeChars](char c) { return IsAlnum(c) || extraScopeChars.find(c) != View::npos; })) {
            return false;
        }
        address = address.substr(0, percent);
    }
    unsigned groups = 0;
    auto compression = address.find("::");
    if (compression == View::npos) {
        return address.find(':') != View::npos && CountIpv6Groups(address, true, groups) && groups == 8;
    }
    return CountIpv6Groups(address.substr(0, compression), false, groups) &&
        CountIpv6Groups(address.substr(compression + 2), true, groups) && groups < 8;
}

bool IsHostname(View host)
{
    const char *first = host.data();
    while (!host.empty()) {
        auto dot = host.find('.');
        auto label = host.substr(0, dot);
        if (label.empty() || !IsAlnum(label.front()) || !IsAlnum(label.back()) ||
            !std::all_of(label.begin(), label.end(), [](char c) { return IsAlnum(c) || c == '-'; })) {
            return false;
        }
        if (dot == View::npos || dot == host.size() - 1) {
            return host.data() == first || IsAlpha(label.front());
        }
        host.remove_prefix(dot + 1);
    }
    return false;
}

bool ParseServer(View authority, Uri &uri, View extraScopeChars)
{
    Component userInfo;
    const auto at = authority.find('@');
    if (at != View::npos) {
        userInfo = authority.substr(0, at);
        authority.remove_prefix(at + 1);
        if (!IsComponent(*userInfo, ";:&=+$,")) {
            return false;
        }
    }
    if (authority.empty()) {
        return false;
    }

    View host;
    if (authority.front() == '[') {
        auto bracket = authority.find(']');
        if (bracket == View::npos || !IsIpv6(authority.substr(1, bracket - 1), extraScopeChars)) {
            return false;
        }
        host = authority.substr(0, bracket + 1);
    } else {
        host = authority.substr(0, authority.find(':'));
        if (!IsIpv4(host) && !IsHostname(host)) {
            return false;
        }
    }
    authority.remove_prefix(host.size());
    if (!authority.empty() && (authority.front() != ':' ||
        !IsDecimalWithin(authority.substr(1), std::numeric_limits<int32_t>::max()))) {
        return false;
    }
    uri.userInfo = userInfo;
    uri.host = host;
    return true;
}

bool ParseUri(View input, Uri &uri, View extraScopeChars)
{
    constexpr View uriReserved = ";/?:@&=+$,[]";
    const auto hash = input.find('#');
    if (hash != View::npos) {
        uri.fragment = input.substr(hash + 1);
        input = input.substr(0, hash);
        if (!IsComponent(*uri.fragment, uriReserved)) {
            return false;
        }
    }
    const auto schemeEnd = input.find_first_of(":/?");
    if (schemeEnd != View::npos && input[schemeEnd] == ':') {
        auto scheme = input.substr(0, schemeEnd);
        if (scheme.empty() || !IsAlpha(scheme.front()) ||
            !std::all_of(scheme.begin() + 1, scheme.end(),
                [](char c) { return IsAlnum(c) || c == '+' || c == '-' || c == '.'; })) {
            return false;
        }
        uri.scheme = scheme;
        input.remove_prefix(schemeEnd + 1);
        if (input.empty()) {
            return false;
        }
        if (input.front() != '/') {
            // Opaque URI: everything before the fragment belongs to the scheme-specific part.
            return IsComponent(input, uriReserved);
        }
    }
    if (input.substr(0, 2) == "//") {
        input.remove_prefix(2);
        if (input.empty() && !uri.fragment) {
            return false;
        }
        auto authority = input.substr(0, input.find_first_of("/?"));
        if (!authority.empty()) {
            uri.authority = authority;
            if (!ParseServer(authority, uri, extraScopeChars) && !IsComponent(authority, ";:@&=+$,")) {
                return false;
            }
        }
        input.remove_prefix(authority.size());
    }

    const auto query = input.find('?');
    if (query != View::npos) {
        uri.query = input.substr(query + 1);
        if (!IsComponent(*uri.query, uriReserved)) {
            return false;
        }
    }
    uri.path = input.substr(0, query);
    return IsComponent(*uri.path, ";/@:&=+$,");
}

bool Write(std::string &result, Component component)
{
    if (!component) {
        return false;
    }
    if (component->empty()) {
        result.clear();
    } else {
        result.assign(*component);
    }
    return true;
}

} // namespace

bool Extract(std::string &result, View url, View part, View extraScopeChars)
{
    std::string validUtf8;
    Uri uri;
    if (!ParseUri(ReplaceMalformedUtf8(url, validUtf8), uri, extraScopeChars)) {
        return false;
    }
    if (part == "HOST") {
        return Write(result, uri.host);
    }
    if (part == "PATH") {
        return Write(result, uri.path);
    }
    if (part == "QUERY") {
        return Write(result, uri.query);
    }
    if (part == "REF") {
        return Write(result, uri.fragment);
    }
    if (part == "PROTOCOL") {
        return Write(result, uri.scheme);
    }
    if (part == "AUTHORITY") {
        return Write(result, uri.authority);
    }
    if (part == "USERINFO") {
        return Write(result, uri.userInfo);
    }
    if (part == "FILE" && Write(result, uri.path)) {
        if (uri.query) {
            result.push_back('?');
            result.append(*uri.query);
        }
        return true;
    }
    return false;
}

bool ExtractQueryValue(std::string &result, View url, View key, View extraScopeChars)
{
    std::string validUtf8;
    Uri uri;
    if (!ParseUri(ReplaceMalformedUtf8(url, validUtf8), uri, extraScopeChars) || !uri.query) {
        return false;
    }
    // Gluten only sends keys without Java regex metacharacters. For those keys,
    // the first raw query field beginning with key= is the first regex match.
    auto query = *uri.query;
    while (!query.empty()) {
        auto ampersand = query.find('&');
        auto field = query.substr(0, ampersand);
        if (field.size() > key.size() && field[key.size()] == '=' && field.substr(0, key.size()) == key) {
            return Write(result, field.substr(key.size() + 1));
        }
        if (ampersand == View::npos) {
            return false;
        }
        query.remove_prefix(ampersand + 1);
    }
    return false;
}

} // namespace omniruntime::vectorization::spark_parse_url
