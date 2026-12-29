#pragma once

#include <string>
#include <unordered_map>
#include <vector>

namespace switchiptv {

enum class MediaKind {
    Live,
    Movie,
    Series,
    Episode
};

struct Channel {
    std::string name;
    std::string url;
    std::string group;
    std::string tvg_id;
    std::string tvg_name;
    std::string tvg_url;
    std::string logo;
    std::string user_agent;
    std::string referrer;
    std::string catchup;
    std::string catchup_days;
    std::string catchup_source;
    std::string timeshift;
    bool radio = false;

    MediaKind kind = MediaKind::Live;
    std::string series_id;
    std::string category_id;
    std::string plot;
    std::string rating;
    std::string release_date;
    std::string genre;
    std::string duration;
    int season_number = 0;
    int episode_number = 0;

    bool is_vod() const { return kind == MediaKind::Movie || kind == MediaKind::Episode; }
};

struct Playlist {
    std::string name;
    std::string epg_url;
    std::vector<Channel> channels;
};

struct SeriesSeason {
    int number = 0;
    std::string name;
    std::string cover;
    std::vector<Channel> episodes;
};

struct SeriesInfo {
    std::string title;
    std::string cover;
    std::string plot;
    std::string genre;
    std::string rating;
    std::string release_date;
    std::vector<SeriesSeason> seasons;
};

struct XtreamAccountInfo {
    bool authenticated = false;
    std::string status;
    std::string exp_date;
    std::string message;
};

std::string url_encode(const std::string& value);
std::string url_decode(const std::string& value);

class M3uParser {
public:
    static Playlist parse(const std::string& text, const std::string& fallback_name = "Playlist");
};

struct XtreamSource {
    std::string base_url;
    std::string username;
    std::string password;

    bool valid() const { return !base_url.empty() && !username.empty() && !password.empty(); }
    std::string api_url(const std::string& action = {}, const std::string& extra_query = {}) const;
    std::string xmltv_url() const;
    std::string live_stream_url(const std::string& stream_id, const std::string& ext = "ts") const;
    std::string vod_stream_url(const std::string& stream_id, const std::string& ext = "mp4") const;
    std::string series_stream_url(const std::string& episode_id, const std::string& ext = "mp4") const;
    std::string to_uri() const;
};

class XtreamParser {
public:
    static bool parse_source(const std::string& source, XtreamSource& result);
    static XtreamSource normalize_account(const std::string& server,
                                          const std::string& username,
                                          const std::string& password);
    static XtreamAccountInfo parse_account_info(const std::string& json);
    static std::unordered_map<std::string, std::string> parse_categories(const std::string& json);
    static Playlist parse_live(const std::string& json, const XtreamSource& source,
                               const std::string& fallback_name = "Xtream Live",
                               const std::unordered_map<std::string, std::string>& categories = {});
    static Playlist parse_vod(const std::string& json, const XtreamSource& source,
                              const std::string& fallback_name = "Xtream Movies",
                              const std::unordered_map<std::string, std::string>& categories = {});
    static Playlist parse_series(const std::string& json, const XtreamSource& source,
                                 const std::string& fallback_name = "Xtream Series",
                                 const std::unordered_map<std::string, std::string>& categories = {});
    static SeriesInfo parse_series_info(const std::string& json, const XtreamSource& source,
                                        const std::string& fallback_title = {});
};

} // namespace switchiptv
