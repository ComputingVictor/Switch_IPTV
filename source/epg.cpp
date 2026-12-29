#include "epg.hpp"

#include "http_client.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <zlib.h>

namespace switchiptv {
namespace {

std::string attribute(const std::string& tag, const std::string& name) {
    const std::string key = name + "=";
    std::size_t p = 0;
    while ((p = tag.find(key, p)) != std::string::npos) {
        if (p > 0 && !std::isspace(static_cast<unsigned char>(tag[p - 1]))) {
            p += key.size();
            continue;
        }
        p += key.size();
        if (p >= tag.size() || (tag[p] != '"' && tag[p] != '\'')) return {};
        const char quote = tag[p++];
        const auto end = tag.find(quote, p);
        return end == std::string::npos ? std::string{} : tag.substr(p, end - p);
    }
    return {};
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string strip_cdata(std::string value) {
    const std::string prefix = "<![CDATA[";
    const std::string suffix = "]]>";
    if (value.size() >= prefix.size() + suffix.size() &&
        value.compare(0, prefix.size(), prefix) == 0 &&
        value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return value.substr(prefix.size(), value.size() - prefix.size() - suffix.size());
    }
    return value;
}

std::string decode_entities(std::string value) {
    value = strip_cdata(std::move(value));
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '&') {
            out.push_back(value[i]);
            continue;
        }
        const auto semi = value.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back(value[i]);
            continue;
        }
        const std::string ent = value.substr(i + 1, semi - i - 1);
        if (ent == "amp") out.push_back('&');
        else if (ent == "lt") out.push_back('<');
        else if (ent == "gt") out.push_back('>');
        else if (ent == "quot") out.push_back('"');
        else if (ent == "apos") out.push_back('\'');
        else if (ent.size() >= 2 && ent[0] == '#') {
            char* end = nullptr;
            unsigned long cp = 0;
            if (ent[1] == 'x' || ent[1] == 'X') cp = std::strtoul(ent.c_str() + 2, &end, 16);
            else cp = std::strtoul(ent.c_str() + 1, &end, 10);
            if (end && *end == '\0' && cp > 0 && cp <= 0x10FFFF) {
                append_utf8(out, static_cast<std::uint32_t>(cp));
            } else {
                out.append(value, i, semi - i + 1);
            }
        } else {
            out.append(value, i, semi - i + 1);
        }
        i = semi;
    }
    return out;
}

std::int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097LL + static_cast<int>(doe) - 719468;
}

std::int64_t xmltv_time(const std::string& value) {
    if (value.size() < 14) return 0;
    auto number = [&](std::size_t p, std::size_t n) {
        int v = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (!std::isdigit(static_cast<unsigned char>(value[p + i]))) return -1;
            v = v * 10 + (value[p + i] - '0');
        }
        return v;
    };
    const int y = number(0, 4), m = number(4, 2), d = number(6, 2);
    const int hh = number(8, 2), mm = number(10, 2), ss = number(12, 2);
    if (y < 0 || m <= 0 || d <= 0 || hh < 0 || mm < 0 || ss < 0) return 0;
    std::int64_t epoch = days_from_civil(y, static_cast<unsigned>(m), static_cast<unsigned>(d)) * 86400LL +
                         hh * 3600 + mm * 60 + ss;
    const auto space = value.find(' ', 14);
    if (space != std::string::npos && space + 5 < value.size() &&
        (value[space + 1] == '+' || value[space + 1] == '-')) {
        const int oh = number(space + 2, 2), om = number(space + 4, 2);
        if (oh >= 0 && om >= 0) {
            const int offset = (oh * 60 + om) * 60;
            epoch += value[space + 1] == '+' ? -offset : offset;
        }
    }
    return epoch;
}

std::string normalized_id(const std::string& value) {
    std::string result;
    result.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c)) result.push_back(static_cast<char>(std::tolower(c)));
    }
    return result;
}

std::string maybe_gunzip(const std::string& data) {
    if (data.size() < 2 || static_cast<unsigned char>(data[0]) != 0x1F ||
        static_cast<unsigned char>(data[1]) != 0x8B) {
        return data;
    }
    z_stream stream{};
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    stream.avail_in = static_cast<uInt>(data.size());
    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK) return {};
    std::string result;
    std::array<char, 16384> buffer{};
    int status = Z_OK;
    while (status == Z_OK) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());
        status = inflate(&stream, Z_NO_FLUSH);
        result.append(buffer.data(), buffer.size() - stream.avail_out);
    }
    inflateEnd(&stream);
    return status == Z_STREAM_END ? result : std::string{};
}

void parse_xmltv(const std::string& xml,
                 std::unordered_map<std::string, std::vector<EpgProgram>>& result,
                 std::unordered_map<std::string, std::string>& norm_index) {
    std::unordered_map<std::string, std::vector<std::string>> aliases;
    std::size_t channel_pos = 0;
    while ((channel_pos = xml.find("<channel", channel_pos)) != std::string::npos) {
        const auto next_char = channel_pos + 8;
        if (next_char >= xml.size() || !std::isspace(static_cast<unsigned char>(xml[next_char]))) {
            channel_pos = next_char;
            continue;
        }
        const auto tag_end = xml.find('>', channel_pos);
        const auto close = xml.find("</channel>", tag_end);
        if (tag_end == std::string::npos || close == std::string::npos) break;
        const std::string id = attribute(xml.substr(channel_pos, tag_end - channel_pos + 1), "id");
        std::size_t name_pos = tag_end;
        while ((name_pos = xml.find("<display-name", name_pos)) != std::string::npos && name_pos < close) {
            const auto begin = xml.find('>', name_pos);
            const auto end = xml.find("</display-name>", begin);
            if (begin == std::string::npos || end == std::string::npos || end > close) break;
            aliases[id].push_back(decode_entities(xml.substr(begin + 1, end - begin - 1)));
            name_pos = end + 15;
        }
        channel_pos = close + 10;
    }

    std::size_t p = 0;
    while ((p = xml.find("<programme", p)) != std::string::npos) {
        const auto tag_end = xml.find('>', p);
        const auto close = xml.find("</programme>", tag_end);
        if (tag_end == std::string::npos || close == std::string::npos) break;
        const std::string tag = xml.substr(p, tag_end - p + 1);
        const std::string channel = attribute(tag, "channel");
        EpgProgram program{xmltv_time(attribute(tag, "start")), xmltv_time(attribute(tag, "stop")), {}};
        const auto title = xml.find("<title", tag_end);
        if (title != std::string::npos && title < close) {
            const auto begin = xml.find('>', title);
            const auto end = xml.find("</title>", begin);
            if (begin != std::string::npos && end != std::string::npos && end < close) {
                program.title = decode_entities(xml.substr(begin + 1, end - begin - 1));
            }
        }
        if (!channel.empty() && program.start && program.stop && !program.title.empty()) {
            result[channel].push_back(std::move(program));
        }
        p = close + 12;
    }

    for (auto& pair : result) {
        std::sort(pair.second.begin(), pair.second.end(),
                  [](const auto& a, const auto& b) { return a.start < b.start; });
    }

    // Build O(1) normalized lookup index including display-name aliases without duplicating vectors.
    for (const auto& pair : result) {
        const std::string norm = normalized_id(pair.first);
        if (!norm.empty()) norm_index.emplace(norm, pair.first);
    }
    for (const auto& alias : aliases) {
        if (!result.count(alias.first)) continue;
        for (const auto& name : alias.second) {
            if (name.empty()) continue;
            const std::string norm = normalized_id(name);
            if (!norm.empty()) norm_index.emplace(norm, alias.first);
        }
    }
}

std::string read_epg_source(const std::string& url, const std::atomic<bool>* cancel) {
    if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0) {
        return HttpClient{}.get(url, 45, cancel);
    }
    std::ifstream input(url, std::ios::binary);
    if (!input) return {};
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

} // namespace

EpgGuide::~EpgGuide() {
    stop();
}

void EpgGuide::stop() {
    stop_requested_ = true;
    if (worker_.joinable()) worker_.join();
    loading_ = false;
}

void EpgGuide::clear() {
    stop();
    std::lock_guard<std::mutex> lock(mutex_);
    programs_.clear();
    normalized_index_.clear();
}

void EpgGuide::load_from_data(const std::string& data) {
    const std::string xml = maybe_gunzip(data);
    std::unordered_map<std::string, std::vector<EpgProgram>> parsed;
    std::unordered_map<std::string, std::string> index;
    if (!xml.empty()) parse_xmltv(xml, parsed, index);
    std::lock_guard<std::mutex> lock(mutex_);
    programs_.swap(parsed);
    normalized_index_.swap(index);
}

void EpgGuide::load_async(const std::string& url) {
    stop();
    if (url.empty()) return;
    stop_requested_ = false;
    loading_ = true;
    worker_ = std::thread([this, url] {
        try {
            const std::string raw = read_epg_source(url, &stop_requested_);
            if (!stop_requested_.load() && !raw.empty()) {
                load_from_data(raw);
            }
        } catch (...) {
        }
        loading_ = false;
    });
}

const std::vector<EpgProgram>* EpgGuide::find_programs_locked(const std::string& id) const {
    if (id.empty()) return nullptr;
    auto it = programs_.find(id);
    if (it != programs_.end()) return &it->second;
    const std::string norm = normalized_id(id);
    if (norm.empty()) return nullptr;
    const auto idx = normalized_index_.find(norm);
    if (idx == normalized_index_.end()) return nullptr;
    it = programs_.find(idx->second);
    return it == programs_.end() ? nullptr : &it->second;
}

std::string EpgGuide::now(const std::string& id) const {
    const auto current = static_cast<std::int64_t>(
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    return now_at(id, current);
}

std::string EpgGuide::next(const std::string& id) const {
    const auto current = static_cast<std::int64_t>(
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    return next_at(id, current);
}

std::string EpgGuide::now_at(const std::string& id, std::int64_t current) const {
    if (id.empty()) return {};
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* list = find_programs_locked(id);
    if (!list) return {};
    for (const auto& p : *list) {
        if (p.start <= current && current < p.stop) return p.title;
        if (p.start > current) break;
    }
    return {};
}

std::string EpgGuide::next_at(const std::string& id, std::int64_t current) const {
    if (id.empty()) return {};
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* list = find_programs_locked(id);
    if (!list) return {};
    for (const auto& p : *list) {
        if (p.start > current) return p.title;
    }
    return {};
}

} // namespace switchiptv
