#include "epg.hpp"

#include <cassert>
#include <iostream>
#include <string>

using namespace switchiptv;

int main() {
    const std::string xml =
        R"(<?xml version="1.0" encoding="UTF-8"?>
        <tv>
            <channel id="bbc.one.uk">
                <display-name>BBC One HD</display-name>
            </channel>
            <programme start="20261229120000 +0000" stop="20261229130000 +0000" channel="bbc.one.uk">
                <title lang="en">News &amp; Weather &#39;Live&#39;</title>
            </programme>
            <programme start="20261229130000 +0000" stop="20261229140000 +0000" channel="bbc.one.uk">
                <title><![CDATA[Afternoon Drama & More]]></title>
            </programme>
        </tv>)";

    EpgGuide guide;
    guide.load_from_data(xml);

    // 2026-12-29 12:30:00 UTC = 1798547400
    const std::int64_t ts = 1798547400LL;
    assert(guide.now_at("bbc.one.uk", ts) == "News & Weather 'Live'");
    assert(guide.next_at("bbc.one.uk", ts) == "Afternoon Drama & More");

    // O(1) normalized alias lookup
    assert(guide.now_at("BBC-One HD!", ts) == "News & Weather 'Live'");
    assert(guide.next_at("bbconehd", ts) == "Afternoon Drama & More");

    // Unknown channel returns empty
    assert(guide.now_at("unknown.channel", ts).empty());

    guide.clear();
    assert(guide.now_at("bbc.one.uk", ts).empty());

    std::cout << "epg tests: OK\n";
    return 0;
}
