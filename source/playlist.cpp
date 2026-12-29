#include "playlist.hpp"

#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace switchiptv {
namespace {

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

std::string strip_wrapping_quotes(std::string s) {
    s = trim(std::move(s));
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\''))) {
        s = s.substr(1, s.size() - 2);
    }
    return trim(std::move(s));
}

std::string sanitize_extension(std::string ext, const char* fallback) {
    ext = trim(std::move(ext));
    while (!ext.empty() && ext.front() == '.') ext.erase(ext.begin());
    std::string clean;
    for (unsigned char c : ext) {
        if (std::isalnum(c)) clean.push_back(static_cast<char>(std::tolower(c)));
    }
    return clean.empty() ? std::string(fallback) : clean;
}

std::size_t find_unquoted_comma(const std::string& line) {
    char quote = '\0';
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quote != '\0') {
            if (c == quote) quote = '\0';
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == ',') {
            return i;
        }
    }
    return std::string::npos;
}

std::unordered_map<std::string, std::string> attributes(const std::string& line) {
    std::unordered_map<std::string, std::string> out;
    const auto end = find_unquoted_comma(line);
    const auto fields = line.substr(0, end);
    const bool extinf = fields.rfind("#EXTINF:", 0) == 0;
    std::size_t p = extinf ? fields.find(':') : fields.find(' ');
    if (p == std::string::npos) return out;
    ++p;
    if (extinf) {
        p = fields.find_first_of(" \t", p);
        if (p == std::string::npos) return out;
    }
    while (p < fields.size()) {
        while (p < fields.size() && std::isspace(static_cast<unsigned char>(fields[p]))) ++p;
        const auto eq = fields.find('=', p);
        if (eq == std::string::npos) break;
        std::string key = trim(fields.substr(p, eq - p));
        p = eq + 1;
        std::string value;
        if (p < fields.size() && (fields[p] == '"' || fields[p] == '\'')) {
            const char quote = fields[p++];
            const auto close = fields.find(quote, p);
            if (close == std::string::npos) break;
            value = fields.substr(p, close - p);
            p = close + 1;
        } else {
            const auto space = fields.find_first_of(" \t", p);
            value = fields.substr(p, space == std::string::npos ? space : space - p);
            p = space == std::string::npos ? fields.size() : space + 1;
        }
        out[key] = value;
    }
    return out;
}

std::string get_attr(const std::unordered_map<std::string, std::string>& attrs, const char* key) {
    const auto it = attrs.find(key);
    return it == attrs.end() ? std::string{} : it->second;
}

bool truthy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value == "1" || value == "true" || value == "yes";
}

std::string query_param(const std::string& query, const std::string& key) {
    std::size_t pos = 0;
    while (pos <= query.size()) {
        const auto amp = query.find('&', pos);
        const auto part = query.substr(pos, amp == std::string::npos ? amp : amp - pos);
        const auto eq = part.find('=');
        if (eq != std::string::npos && part.substr(0, eq) == key) {
            return url_decode(part.substr(eq + 1));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return {};
}

std::string resolve_category(const JsonValue& item,
                             const std::unordered_map<std::string, std::string>& categories) {
    std::string name = item.string_field("category_name");
    if (!name.empty()) return name;
    const std::string cat_id = item.string_field("category_id");
    if (!cat_id.empty()) {
        const auto it = categories.find(cat_id);
        if (it != categories.end() && !it->second.empty()) return it->second;
    }
    if (const auto* ids = item.find("category_ids"); ids && ids->is_array()) {
        for (const auto& entry : ids->as_array()) {
            const auto it = categories.find(entry.as_string());
            if (it != categories.end() && !it->second.empty()) return it->second;
        }
    }
    return {};
}

Channel parse_episode_item(const JsonValue& ep, const XtreamSource& source, int fallback_season,
                           const std::string& fallback_cover, const std::string& series_title) {
    Channel ch;
    const std::string id = ep.string_field("id");
    if (id.empty()) return ch;

    const std::string ext = sanitize_extension(ep.string_field("container_extension"), "mp4");
    ch.kind = MediaKind::Episode;
    ch.url = source.series_stream_url(id, ext);
    ch.season_number = ep.int_field("season", fallback_season);
    ch.episode_number = ep.int_field("episode_num", 0);

    std::string title = trim(ep.string_field("title"));
    if (title.empty()) {
        if (ch.episode_number > 0) title = "Episode " + std::to_string(ch.episode_number);
        else title = "Episode " + id;
    }
    ch.name = title;
    ch.group = series_title.empty() ? ("Season " + std::to_string(ch.season_number)) : series_title;
    ch.logo = fallback_cover;

    if (const auto* info = ep.find("info"); info && info->is_object()) {
        const std::string img = info->string_field("movie_image");
        if (!img.empty()) ch.logo = img;
        ch.plot = info->string_field("plot");
        ch.duration = info->string_field("duration");
        ch.rating = info->string_field("rating");
        ch.release_date = info->string_field("releasedate");
        if (ch.release_date.empty()) ch.release_date = info->string_field("release_date");
    }
    return ch;
}

} // namespace

std::string url_encode(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out.append(buf);
        }
    }
    return out;
}

std::string url_decode(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int hi = hex_val(value[i + 1]);
            const int lo = hex_val(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (value[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(value[i]);
    }
    return out;
}

std::string XtreamSource::api_url(const std::string& action, const std::string& extra_query) const {
    std::string url = base_url + "/player_api.php?username=" + url_encode(username) +
                      "&password=" + url_encode(password);
    if (!action.empty()) url += "&action=" + url_encode(action);
    if (!extra_query.empty()) {
        if (extra_query.front() != '&') url.push_back('&');
        url += extra_query;
    }
    return url;
}

std::string XtreamSource::xmltv_url() const {
    return base_url + "/xmltv.php?username=" + url_encode(username) +
           "&password=" + url_encode(password);
}

std::string XtreamSource::live_stream_url(const std::string& stream_id, const std::string& ext) const {
    if (stream_id.empty()) return {};
    return base_url + "/live/" + url_encode(username) + "/" + url_encode(password) + "/" +
           stream_id + "." + sanitize_extension(ext, "ts");
}

std::string XtreamSource::vod_stream_url(const std::string& stream_id, const std::string& ext) const {
    if (stream_id.empty()) return {};
    return base_url + "/movie/" + url_encode(username) + "/" + url_encode(password) + "/" +
           stream_id + "." + sanitize_extension(ext, "mp4");
}

std::string XtreamSource::series_stream_url(const std::string& episode_id, const std::string& ext) const {
    if (episode_id.empty()) return {};
    return base_url + "/series/" + url_encode(username) + "/" + url_encode(password) + "/" +
           episode_id + "." + sanitize_extension(ext, "mp4");
}

std::string XtreamSource::to_uri() const {
    if (!valid()) return {};
    std::string scheme_prefix = "xtream://";
    std::string host_part = base_url;
    if (host_part.rfind("https://", 0) == 0) {
        scheme_prefix = "xtreams://";
        host_part = host_part.substr(8);
    } else if (host_part.rfind("http://", 0) == 0) {
        host_part = host_part.substr(7);
    }
    return scheme_prefix + host_part + "/" + url_encode(username) + "/" + url_encode(password);
}

Playlist M3uParser::parse(const std::string& input, const std::string& fallback_name) {
    std::string text = input;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    std::istringstream stream(text);
    std::string line;
    bool found_header = false;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string trimmed = trim(line);
        if (trimmed.empty()) continue;
        if (trimmed.rfind("#EXTM3U", 0) == 0) {
            line = trimmed;
            found_header = true;
        }
        break;
    }
    if (!found_header)
        throw std::runtime_error("The content is not a valid M3U playlist");

    Playlist result;
    result.name = fallback_name;
    const auto header = attributes(line);
    result.epg_url = get_attr(header, "x-tvg-url");
    if (result.epg_url.empty()) result.epg_url = get_attr(header, "url-tvg");

    Channel pending;
    bool have_info = false;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        line = trim(line);
        if (line.empty()) continue;
        if (line.rfind("#EXTINF:", 0) == 0) {
            pending = {};
            have_info = true;
            const auto attrs = attributes(line);
            const auto comma = find_unquoted_comma(line);
            pending.name = comma == std::string::npos ? get_attr(attrs, "tvg-name") : trim(line.substr(comma + 1));
            if (pending.name.empty()) pending.name = get_attr(attrs, "tvg-name");
            pending.tvg_id = get_attr(attrs, "tvg-id");
            pending.tvg_name = get_attr(attrs, "tvg-name");
            pending.tvg_url = get_attr(attrs, "tvg-url");
            pending.logo = get_attr(attrs, "tvg-logo");
            pending.group = get_attr(attrs, "group-title");
            pending.user_agent = get_attr(attrs, "user-agent");
            pending.referrer = get_attr(attrs, "http-referrer");
            if (pending.referrer.empty()) pending.referrer = get_attr(attrs, "http-referer");
            pending.catchup = get_attr(attrs, "catchup");
            pending.catchup_days = get_attr(attrs, "catchup-days");
            pending.catchup_source = get_attr(attrs, "catchup-source");
            pending.timeshift = get_attr(attrs, "timeshift");
            pending.radio = truthy(get_attr(attrs, "radio"));
            pending.kind = MediaKind::Live;
        } else if (have_info && line.rfind("#EXTGRP:", 0) == 0) {
            pending.group = trim(line.substr(8));
        } else if (have_info && line.rfind("#EXTVLCOPT:http-user-agent=", 0) == 0) {
            pending.user_agent = trim(line.substr(27));
        } else if (have_info && line.rfind("#EXTVLCOPT:http-referrer=", 0) == 0) {
            pending.referrer = trim(line.substr(25));
        } else if (have_info && line.rfind("#EXTVLCOPT:http-referer=", 0) == 0) {
            pending.referrer = trim(line.substr(24));
        } else if (have_info && line[0] != '#') {
            pending.url = line;
            if (pending.name.empty()) pending.name = pending.url;
            result.channels.push_back(std::move(pending));
            pending = {};
            have_info = false;
        }
    }
    return result;
}

bool XtreamParser::parse_source(const std::string& raw_source, XtreamSource& result) {
    const std::string source = strip_wrapping_quotes(raw_source);
    const auto scheme = source.find("://");
    if (scheme == std::string::npos) return false;
    const std::string proto = source.substr(0, scheme);
    const auto authority_start = scheme + 3;
    const auto first_slash = source.find('/', authority_start);
    const auto query_pos = source.find('?', authority_start);

    // Format 1: http(s)://host[:port]/player_api.php?username=...&password=...
    //        or http(s)://host[:port]/get.php?username=...&password=...
    if (query_pos != std::string::npos && (proto == "http" || proto == "https")) {
        const std::string path = first_slash == std::string::npos
            ? std::string{}
            : source.substr(first_slash, query_pos - first_slash);
        if (path.find("player_api.php") != std::string::npos || path.find("get.php") != std::string::npos) {
            const std::string query = source.substr(query_pos + 1);
            const std::string user = query_param(query, "username");
            const std::string pass = query_param(query, "password");
            if (!user.empty() && !pass.empty()) {
                std::string base = source.substr(0, first_slash);
                // Preserve any subdirectory before /player_api.php or /get.php
                const auto last_slash = path.rfind('/');
                if (last_slash != std::string::npos && last_slash > 0) {
                    base += path.substr(0, last_slash);
                }
                while (!base.empty() && base.back() == '/') base.pop_back();
                result.base_url = base;
                result.username = user;
                result.password = pass;
                return result.valid();
            }
        }
    }

    // Format 2: http(s)://user:pass@host[:port][/...] (with or without trailing slash)
    const auto authority_end = std::min(first_slash, query_pos);
    const auto at = source.find('@', authority_start);
    if (at != std::string::npos && at < authority_end) {
        const auto colon = source.find(':', authority_start);
        if (colon == std::string::npos || colon > at) return false;
        std::string normalized_proto = proto;
        if (normalized_proto == "xtream") normalized_proto = "http";
        else if (normalized_proto == "xtreams") normalized_proto = "https";
        const std::string host = source.substr(at + 1, authority_end == std::string::npos ? std::string::npos : authority_end - at - 1);
        result.base_url = normalized_proto + "://" + host;
        result.username = url_decode(source.substr(authority_start, colon - authority_start));
        result.password = url_decode(source.substr(colon + 1, at - colon - 1));
    } else if (proto == "xtream" || proto == "xtreams") {
        // Format 3: xtream(s)://host[:port]/user/pass
        if (first_slash == std::string::npos) return false;
        const auto second_slash = source.find('/', first_slash + 1);
        if (second_slash == std::string::npos) return false;
        const auto third_slash = source.find('/', second_slash + 1);
        const std::string host = source.substr(authority_start, first_slash - authority_start);
        result.base_url = (proto == "xtreams" ? "https://" : "http://") + host;
        result.username = url_decode(source.substr(first_slash + 1, second_slash - first_slash - 1));
        result.password = url_decode(source.substr(second_slash + 1,
            third_slash == std::string::npos ? std::string::npos : third_slash - second_slash - 1));
    } else {
        return false;
    }

    while (!result.base_url.empty() && result.base_url.back() == '/') result.base_url.pop_back();
    return result.valid();
}

XtreamSource XtreamParser::normalize_account(const std::string& raw_server,
                                             const std::string& raw_username,
                                             const std::string& raw_password) {
    XtreamSource out;
    std::string server = strip_wrapping_quotes(raw_server);
    std::string user = trim(raw_username);
    std::string pass = trim(raw_password);

    // If the user pasted a complete xtream://, get.php, player_api.php, or user:pass@host URL
    // into the server field, extract everything cleanly.
    XtreamSource parsed;
    if (parse_source(server, parsed)) {
        out = parsed;
        if (!user.empty()) out.username = user;
        if (!pass.empty()) out.password = pass;
        return out;
    }

    if (server.empty()) return out;
    if (server.find("://") == std::string::npos) server = "http://" + server;
    if (server.rfind("xtream://", 0) == 0) server.replace(0, 9, "http://");
    else if (server.rfind("xtreams://", 0) == 0) server.replace(0, 10, "https://");

    // Strip /player_api.php or /get.php suffix if user pasted it without query string.
    const auto q = server.find('?');
    if (q != std::string::npos) server.erase(q);
    for (const char* suffix : {"/player_api.php", "/get.php", "/xmltv.php"}) {
        const std::size_t len = std::char_traits<char>::length(suffix);
        if (server.size() >= len && server.compare(server.size() - len, len, suffix) == 0) {
            server.erase(server.size() - len);
        }
    }
    while (!server.empty() && server.back() == '/') server.pop_back();

    out.base_url = server;
    out.username = user;
    out.password = pass;
    return out;
}

XtreamAccountInfo XtreamParser::parse_account_info(const std::string& json) {
    XtreamAccountInfo info;
    JsonValue root;
    if (!JsonValue::parse(json, root) || !root.is_object()) {
        info.message = "Invalid JSON response from Xtream server";
        return info;
    }
    const auto* user_info = root.find("user_info");
    if (!user_info || !user_info->is_object()) {
        info.message = "Unexpected Xtream response (missing user_info)";
        return info;
    }
    info.authenticated = user_info->bool_field("auth", false);
    info.status = user_info->string_field("status");
    info.exp_date = user_info->string_field("exp_date");
    info.message = user_info->string_field("message");
    if (!info.authenticated && info.message.empty()) {
        info.message = "Xtream authentication failed";
    }
    return info;
}

std::unordered_map<std::string, std::string> XtreamParser::parse_categories(const std::string& json) {
    std::unordered_map<std::string, std::string> out;
    JsonValue root;
    if (!JsonValue::parse(json, root) || !root.is_array()) return out;
    for (const auto& item : root.as_array()) {
        if (!item.is_object()) continue;
        const std::string id = item.string_field("category_id");
        const std::string name = trim(item.string_field("category_name"));
        if (!id.empty() && !name.empty()) out[id] = name;
    }
    return out;
}

Playlist XtreamParser::parse_live(const std::string& json, const XtreamSource& source,
                                  const std::string& fallback_name,
                                  const std::unordered_map<std::string, std::string>& categories) {
    Playlist result;
    result.name = fallback_name;
    if (source.valid()) result.epg_url = source.xmltv_url();

    JsonValue root;
    if (!JsonValue::parse(json, root) || !root.is_array()) return result;

    for (const auto& item : root.as_array()) {
        if (!item.is_object()) continue;
        const std::string id = item.string_field("stream_id");
        const std::string name = trim(item.string_field("name"));
        if (id.empty() || name.empty()) continue;

        Channel channel;
        channel.kind = MediaKind::Live;
        channel.name = name;
        channel.category_id = item.string_field("category_id");
        channel.group = resolve_category(item, categories);
        channel.logo = item.string_field("stream_icon");
        channel.tvg_id = item.string_field("epg_channel_id");
        channel.url = source.live_stream_url(id, "ts");
        if (!channel.url.empty()) result.channels.push_back(std::move(channel));
    }
    return result;
}

Playlist XtreamParser::parse_vod(const std::string& json, const XtreamSource& source,
                                 const std::string& fallback_name,
                                 const std::unordered_map<std::string, std::string>& categories) {
    Playlist result;
    result.name = fallback_name;

    JsonValue root;
    if (!JsonValue::parse(json, root) || !root.is_array()) return result;

    for (const auto& item : root.as_array()) {
        if (!item.is_object()) continue;
        const std::string id = item.string_field("stream_id");
        const std::string name = trim(item.string_field("name"));
        if (id.empty() || name.empty()) continue;

        const std::string ext = sanitize_extension(item.string_field("container_extension"), "mp4");
        Channel channel;
        channel.kind = MediaKind::Movie;
        channel.name = name;
        channel.category_id = item.string_field("category_id");
        channel.group = resolve_category(item, categories);
        channel.logo = item.string_field("stream_icon");
        channel.rating = item.string_field("rating");
        channel.plot = item.string_field("plot");
        channel.release_date = item.string_field("year");
        channel.url = source.vod_stream_url(id, ext);
        if (!channel.url.empty()) result.channels.push_back(std::move(channel));
    }
    return result;
}

Playlist XtreamParser::parse_series(const std::string& json, const XtreamSource& source,
                                    const std::string& fallback_name,
                                    const std::unordered_map<std::string, std::string>& categories) {
    (void)source;
    Playlist result;
    result.name = fallback_name;

    JsonValue root;
    if (!JsonValue::parse(json, root) || !root.is_array()) return result;

    for (const auto& item : root.as_array()) {
        if (!item.is_object()) continue;
        const std::string id = item.string_field("series_id");
        const std::string name = trim(item.string_field("name"));
        if (id.empty() || name.empty()) continue;

        Channel channel;
        channel.kind = MediaKind::Series;
        channel.series_id = id;
        channel.name = name;
        channel.category_id = item.string_field("category_id");
        channel.group = resolve_category(item, categories);
        channel.logo = item.string_field("cover");
        channel.plot = item.string_field("plot");
        channel.genre = item.string_field("genre");
        channel.rating = item.string_field("rating");
        channel.release_date = item.string_field("releaseDate");
        if (channel.release_date.empty()) channel.release_date = item.string_field("release_date");
        // Stable synthetic URI so favorites work seamlessly for Series entries too.
        channel.url = "xtream-series://" + id;
        result.channels.push_back(std::move(channel));
    }
    return result;
}

SeriesInfo XtreamParser::parse_series_info(const std::string& json, const XtreamSource& source,
                                           const std::string& fallback_title) {
    SeriesInfo result;
    result.title = fallback_title;

    JsonValue root;
    if (!JsonValue::parse(json, root) || !root.is_object()) return result;

    if (const auto* info = root.find("info"); info && info->is_object()) {
        const std::string name = trim(info->string_field("name"));
        if (!name.empty()) result.title = name;
        result.cover = info->string_field("cover");
        result.plot = info->string_field("plot");
        result.genre = info->string_field("genre");
        result.rating = info->string_field("rating");
        result.release_date = info->string_field("releaseDate");
        if (result.release_date.empty()) result.release_date = info->string_field("release_date");
    }

    std::map<int, SeriesSeason> season_map;
    if (const auto* seasons = root.find("seasons"); seasons && seasons->is_array()) {
        for (const auto& s : seasons->as_array()) {
            if (!s.is_object()) continue;
            const int num = s.int_field("season_number", 0);
            if (num <= 0) continue;
            auto& entry = season_map[num];
            entry.number = num;
            entry.name = trim(s.string_field("name"));
            if (entry.name.empty()) entry.name = "Season " + std::to_string(num);
            entry.cover = s.string_field("cover");
            if (entry.cover.empty()) entry.cover = s.string_field("cover_big");
        }
    }

    auto add_episode = [&](int fallback_season, const JsonValue& ep) {
        if (!ep.is_object()) return;
        const int num = ep.int_field("season", fallback_season);
        const int season_num = num > 0 ? num : (fallback_season > 0 ? fallback_season : 1);
        auto& season = season_map[season_num];
        if (season.number == 0) {
            season.number = season_num;
            season.name = "Season " + std::to_string(season_num);
        }
        const std::string cover = season.cover.empty() ? result.cover : season.cover;
        Channel ch = parse_episode_item(ep, source, season_num, cover, result.title);
        if (!ch.url.empty()) season.episodes.push_back(std::move(ch));
    };

    if (const auto* episodes = root.find("episodes")) {
        if (episodes->is_object()) {
            for (const auto& kv : episodes->as_object()) {
                int key_season = 0;
                try { key_season = std::stoi(kv.first); } catch (...) { key_season = 1; }
                if (kv.second.is_array()) {
                    for (const auto& ep : kv.second.as_array()) add_episode(key_season, ep);
                }
            }
        } else if (episodes->is_array()) {
            int idx_season = 1;
            for (const auto& entry : episodes->as_array()) {
                if (entry.is_array()) {
                    for (const auto& ep : entry.as_array()) add_episode(idx_season, ep);
                    ++idx_season;
                } else if (entry.is_object()) {
                    add_episode(1, entry);
                }
            }
        }
    }

    for (auto& kv : season_map) {
        if (kv.second.episodes.empty()) continue;
        std::stable_sort(kv.second.episodes.begin(), kv.second.episodes.end(),
                         [](const Channel& a, const Channel& b) {
                             return a.episode_number < b.episode_number;
                         });
        result.seasons.push_back(std::move(kv.second));
    }

    return result;
}

} // namespace switchiptv
