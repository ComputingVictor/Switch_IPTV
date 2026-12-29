#pragma once

#include <set>
#include <string>
#include <vector>

namespace switchiptv {

struct Settings {
    std::string playlist_source;
    std::string playlist_name = "My IPTV";
    std::string epg_source;
    std::vector<std::string> additional_sources;
    std::set<std::string> hidden_groups;

    // Optional Xtream Codes account credentials (alternative or primary source).
    std::string xtream_server;
    std::string xtream_username;
    std::string xtream_password;

    bool has_xtream_account() const {
        return !xtream_server.empty() && !xtream_username.empty() && !xtream_password.empty();
    }
};

class Storage {
public:
    explicit Storage(std::string directory);
    Settings load_settings() const;
    bool save_settings(const Settings& settings) const;
    std::set<std::string> load_favorites() const;
    bool save_favorites(const std::set<std::string>& urls) const;
private:
    std::string directory_;
};

} // namespace switchiptv
