#include "json.hpp"
#include "playlist.hpp"
#include "storage.hpp"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace switchiptv;

static void test_json_parser() {
    JsonValue root;
    assert(JsonValue::parse(
        R"({"str":"hello\/world\n\"quoted\"\u00e9","num":42,"neg":-3.5,"ok":true,"no":false,"empty":null,"arr":[1,"two",{"k":"v"}]})",
        root));
    assert(root.is_object());
    assert(root.string_field("str") == "hello/world\n\"quoted\"\xC3\xA9");
    assert(root.int_field("num") == 42);
    assert(root.string_field("num") == "42");
    assert(root.bool_field("ok") == true);
    assert(root.bool_field("no") == false);
    assert(root.string_field("empty", "fallback") == "fallback");
    assert(root.find("arr") && root.find("arr")->as_array().size() == 3);

    // UTF-16 surrogate pair (\uD83D\uDE00 -> U+1F600)
    JsonValue emoji;
    assert(JsonValue::parse(R"("\uD83D\uDE00")", emoji));
    assert(emoji.as_string() == "\xF0\x9F\x98\x80");

    // Malformed / truncated JSON must fail cleanly without hanging.
    JsonValue bad;
    assert(!JsonValue::parse("{unclosed", bad));
    assert(!JsonValue::parse("[1, 2,", bad));
    assert(!JsonValue::parse("{\"a\": \"unterminated", bad));
    assert(!JsonValue::parse("", bad));
}

static void test_m3u_parser() {
    const std::string m3u =
        "\xEF\xBB\xBF\r\n"
        "#EXTM3U x-tvg-url=\"https://example.test/epg.xml\"\r\n"
        "#EXTINF:-1 tvg-id=\"news.one\" tvg-name=\"News, Live\" tvg-logo=\"https://img/logo.png\" "
        "tvg-url=\"https://example.test/news.xml\" group-title=\"Noticias, 24h\" catchup=\"append\" "
        "catchup-days=\"7\" catchup-source=\"?utc={utc}\" timeshift=\"2\",News One\r\n"
        "#EXTVLCOPT:http-user-agent=AuthorizedClient\r\n"
        "#EXTVLCOPT:http-referer=https://ref.example/\r\n"
        "https://example.test/live.m3u8\r\n"
        "#EXTINF:-1 radio=\"true\" http-referrer=\"https://example.test/\",Radio\n"
        "#EXTGRP:Radio\n"
        "https://example.test/radio.mp3\n";
    auto p = M3uParser::parse(m3u, "Test");
    assert(p.channels.size() == 2);
    assert(p.epg_url == "https://example.test/epg.xml");
    assert(p.channels[0].name == "News One");
    assert(p.channels[0].group == "Noticias, 24h");
    assert(p.channels[0].tvg_name == "News, Live");
    assert(p.channels[0].tvg_url == "https://example.test/news.xml");
    assert(p.channels[0].user_agent == "AuthorizedClient");
    assert(p.channels[0].referrer == "https://ref.example/");
    assert(p.channels[0].catchup == "append" && p.channels[0].catchup_days == "7");
    assert(p.channels[0].catchup_source == "?utc={utc}" && p.channels[0].timeshift == "2");
    assert(p.channels[0].kind == MediaKind::Live && !p.channels[0].is_vod());
    assert(p.channels[1].group == "Radio" && p.channels[1].radio);
    assert(p.channels[1].referrer == "https://example.test/");
}

static void test_xtream_sources_and_urls() {
    XtreamSource xtream;
    assert(XtreamParser::parse_source("xtream://example.test:8080/user/pass", xtream));
    assert(xtream.base_url == "http://example.test:8080");
    assert(xtream.username == "user" && xtream.password == "pass");
    assert(xtream.xmltv_url() == "http://example.test:8080/xmltv.php?username=user&password=pass");

    XtreamSource secure;
    assert(XtreamParser::parse_source("xtreams://tv.example.test/alice/p%40ss", secure));
    assert(secure.base_url == "https://tv.example.test");
    assert(secure.username == "alice" && secure.password == "p@ss");
    assert(secure.api_url("get_live_streams") ==
           "https://tv.example.test/player_api.php?username=alice&password=p%40ss&action=get_live_streams");

    XtreamSource userinfo;
    assert(XtreamParser::parse_source("https://bob:secret@portal.example:8443", userinfo));
    assert(userinfo.base_url == "https://portal.example:8443");
    assert(userinfo.username == "bob" && userinfo.password == "secret");

    XtreamSource get_php;
    assert(XtreamParser::parse_source(
        "http://iptv.example:8080/get.php?username=u1&password=p1&type=m3u_plus&output=ts", get_php));
    assert(get_php.base_url == "http://iptv.example:8080");
    assert(get_php.username == "u1" && get_php.password == "p1");

    XtreamSource player_api;
    assert(XtreamParser::parse_source(
        "https://iptv.example/sub/player_api.php?username=u2&password=p2", player_api));
    assert(player_api.base_url == "https://iptv.example/sub");
    assert(player_api.username == "u2" && player_api.password == "p2");

    auto normalized = XtreamParser::normalize_account("demo.example:8080/player_api.php", "john", "doe");
    assert(normalized.base_url == "http://demo.example:8080");
    assert(normalized.username == "john" && normalized.password == "doe");

    // Plain M3U URL must NOT be misclassified as Xtream.
    XtreamSource not_xtream;
    assert(!XtreamParser::parse_source("https://provider.example/channels.m3u", not_xtream));
}

static void test_xtream_live_vod_series() {
    XtreamSource xtream{"http://example.test:8080", "user", "pass"};

    auto acct = XtreamParser::parse_account_info(
        R"({"user_info":{"auth":1,"status":"Active","exp_date":"1893456000"}})");
    assert(acct.authenticated && acct.status == "Active");

    auto bad_acct = XtreamParser::parse_account_info(
        R"({"user_info":{"auth":0,"status":"Expired","message":"Account expired"}})");
    assert(!bad_acct.authenticated && bad_acct.message == "Account expired");

    auto live_cats = XtreamParser::parse_categories(
        R"([{"category_id":"1","category_name":"News"},{"category_id":"2","category_name":"Sports"}])");
    assert(live_cats.size() == 2 && live_cats["1"] == "News");

    auto live = XtreamParser::parse_live(
        R"([{"name":"Channel One","category_id":"1","stream_id":42,"stream_icon":"https:\/\/img\/logo.png","epg_channel_id":"news.one"},
            {"name":"Channel Null","category_id":"2","stream_id":43,"stream_icon":null,"epg_channel_id":null}])",
        xtream, "Xtream Live", live_cats);
    assert(live.channels.size() == 2);
    assert(live.epg_url == "http://example.test:8080/xmltv.php?username=user&password=pass");
    assert(live.channels[0].group == "News");
    assert(live.channels[0].logo == "https://img/logo.png");
    assert(live.channels[0].url == "http://example.test:8080/live/user/pass/42.ts");
    assert(live.channels[1].group == "Sports");
    assert(live.channels[1].logo.empty() && live.channels[1].tvg_id.empty());

    auto vod_cats = XtreamParser::parse_categories(R"([{"category_id":"10","category_name":"Action"}])");
    auto vod = XtreamParser::parse_vod(
        R"([{"name":"The Matrix","category_id":"10","stream_id":500,"stream_icon":"https:\/\/img\/m.jpg","container_extension":"mkv","rating":"8.7","year":"1999"},
            {"name":"Default Ext Film","category_id":"10","stream_id":501,"container_extension":""}])",
        xtream, "Movies", vod_cats);
    assert(vod.channels.size() == 2);
    assert(vod.channels[0].kind == MediaKind::Movie && vod.channels[0].is_vod());
    assert(vod.channels[0].group == "Action");
    assert(vod.channels[0].rating == "8.7" && vod.channels[0].release_date == "1999");
    assert(vod.channels[0].url == "http://example.test:8080/movie/user/pass/500.mkv");
    assert(vod.channels[1].url == "http://example.test:8080/movie/user/pass/501.mp4");

    auto series_cats = XtreamParser::parse_categories(R"([{"category_id":"20","category_name":"Sci-Fi"}])");
    auto series = XtreamParser::parse_series(
        R"([{"name":"Dark","series_id":77,"category_id":"20","cover":"https:\/\/img\/dark.jpg","plot":"Time travel mystery","genre":"Sci-Fi","rating":"8.8","releaseDate":"2017-12-01"}])",
        xtream, "Series", series_cats);
    assert(series.channels.size() == 1);
    assert(series.channels[0].kind == MediaKind::Series && !series.channels[0].is_vod());
    assert(series.channels[0].series_id == "77");
    assert(series.channels[0].group == "Sci-Fi");
    assert(series.channels[0].logo == "https://img/dark.jpg");
    assert(series.channels[0].url == "xtream-series://77");

    // Series info with object-keyed seasons
    auto info = XtreamParser::parse_series_info(
        R"({
            "seasons":[{"season_number":1,"name":"Season 1"},{"season_number":2,"name":"Season 2"}],
            "info":{"name":"Dark","cover":"https:\/\/img\/dark.jpg","plot":"Full plot","rating":"8.8"},
            "episodes":{
                "2":[{"id":"201","episode_num":1,"title":"Beginnings and Endings","container_extension":"mkv","season":2,"info":{"duration":"00:54:00"}}],
                "1":[
                    {"id":"102","episode_num":2,"title":"Lies","container_extension":"mp4","season":1},
                    {"id":"101","episode_num":1,"title":"Secrets","container_extension":"mkv","season":1,"info":{"duration":"00:51:00"}}
                ]
            }
        })",
        xtream);
    assert(info.title == "Dark");
    assert(info.seasons.size() == 2);
    assert(info.seasons[0].number == 1 && info.seasons[0].episodes.size() == 2);
    assert(info.seasons[0].episodes[0].episode_number == 1);
    assert(info.seasons[0].episodes[0].name == "Secrets");
    assert(info.seasons[0].episodes[0].url == "http://example.test:8080/series/user/pass/101.mkv");
    assert(info.seasons[0].episodes[0].duration == "00:51:00");
    assert(info.seasons[0].episodes[0].is_vod());
    assert(info.seasons[0].episodes[1].episode_number == 2);
    assert(info.seasons[1].number == 2 && info.seasons[1].episodes.size() == 1);
    assert(info.seasons[1].episodes[0].url == "http://example.test:8080/series/user/pass/201.mkv");

    // Series info with array-of-arrays episodes (variant returned by some Xtream panels)
    auto info_arr = XtreamParser::parse_series_info(
        R"({"info":{"name":"ArrayShow"},"episodes":[[{"id":"901","episode_num":1,"title":"Pilot","container_extension":"mp4","season":1}]]})",
        xtream);
    assert(info_arr.seasons.size() == 1);
    assert(info_arr.seasons[0].episodes.size() == 1);
    assert(info_arr.seasons[0].episodes[0].url == "http://example.test:8080/series/user/pass/901.mp4");
}

static void test_storage() {
    const auto dir = std::filesystem::temp_directory_path() / "switchiptv-core-test";
    std::filesystem::remove_all(dir);
    Storage storage(dir.string());

    Settings s;
    s.playlist_source = "https://example.test/list.m3u";
    s.playlist_name = "Demo=IPTV";
    s.epg_source = "https://example.test/epg.xml.gz";
    s.xtream_server = "http://portal.example:8080";
    s.xtream_username = "user=1";
    s.xtream_password = "p\\ss=word";
    s.additional_sources.push_back("xtream://example.test:8080/user/pass");
    s.hidden_groups.insert("Adult");
    assert(s.has_xtream_account());
    assert(storage.save_settings(s));

    auto loaded = storage.load_settings();
    assert(loaded.playlist_source == s.playlist_source);
    assert(loaded.playlist_name == s.playlist_name);
    assert(loaded.epg_source == s.epg_source);
    assert(loaded.xtream_server == s.xtream_server);
    assert(loaded.xtream_username == s.xtream_username);
    assert(loaded.xtream_password == s.xtream_password);
    assert(loaded.additional_sources == s.additional_sources);
    assert(loaded.hidden_groups == s.hidden_groups);

    // Verify Windows CRLF settings files load without stray '\r' characters.
    {
        std::ofstream crlf(dir / "settings.ini", std::ios::binary | std::ios::trunc);
        crlf << "# comment\r\nxtream_server=http://win.example:8080\r\nxtream_username=winuser\r\nxtream_password=winpass\r\n";
    }
    auto loaded_crlf = storage.load_settings();
    assert(loaded_crlf.xtream_server == "http://win.example:8080");
    assert(loaded_crlf.xtream_username == "winuser");
    assert(loaded_crlf.xtream_password == "winpass");

    std::set<std::string> fav{"https://example.test/live.m3u8", "xtream-series://77"};
    assert(storage.save_favorites(fav));
    assert(storage.load_favorites() == fav);
    std::filesystem::remove_all(dir);
}

int main() {
    test_json_parser();
    test_m3u_parser();
    test_xtream_sources_and_urls();
    test_xtream_live_vod_series();
    test_storage();
    std::cout << "core tests: OK\n";
    return 0;
}
