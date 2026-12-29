#include <borealis.hpp>
#include <borealis/views/button.hpp>
#include <borealis/views/bottom_bar.hpp>
#include <borealis/views/dialog.hpp>
#include <borealis/views/image.hpp>
#include <borealis/views/label.hpp>
#include <borealis/views/scrolling_frame.hpp>

#include "epg.hpp"
#include "http_client.hpp"
#include "player.hpp"
#include "playlist.hpp"
#include "storage.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
using namespace switchiptv;

const char* kConfigDir = "sdmc:/switch/SwitchIPTV/config";

const NVGcolor INK = nvgRGB(9, 16, 32);
const NVGcolor PANEL = nvgRGB(18, 29, 51);
const NVGcolor SOFT = nvgRGB(25, 39, 66);
const NVGcolor CYAN = nvgRGB(29, 211, 242);
const NVGcolor GOLD = nvgRGB(250, 196, 72);
const NVGcolor VIOLET = nvgRGB(157, 134, 255);
const NVGcolor CORAL = nvgRGB(255, 82, 92);
const NVGcolor WHITE = nvgRGB(246, 249, 255);
const NVGcolor MUTED = nvgRGB(155, 169, 194);

std::string toLowerCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string cleanSource(std::string source) {
    const auto begin = source.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    const auto end = source.find_last_not_of(" \t\r\n");
    source = source.substr(begin, end - begin + 1);
    if (source.size() >= 2 && ((source.front() == '"' && source.back() == '"') ||
                               (source.front() == '\'' && source.back() == '\''))) {
        source = source.substr(1, source.size() - 2);
    }
    return source;
}

std::string formatDuration(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
    const long total = static_cast<long>(seconds);
    const long hours = total / 3600;
    const long minutes = (total % 3600) / 60;
    const long secs = total % 60;
    char buf[32];
    if (hours > 0) std::snprintf(buf, sizeof(buf), "%ld:%02ld:%02ld", hours, minutes, secs);
    else std::snprintf(buf, sizeof(buf), "%02ld:%02ld", minutes, secs);
    return buf;
}

std::string guideNow(EpgGuide* guide, const Channel& channel) {
    if (!guide || channel.kind != MediaKind::Live) return {};
    std::string value = guide->now(channel.tvg_id);
    if (value.empty()) value = guide->now(channel.tvg_name);
    if (value.empty()) value = guide->now(channel.name);
    return value;
}

std::string guideNext(EpgGuide* guide, const Channel& channel) {
    if (!guide || channel.kind != MediaKind::Live) return {};
    std::string value = guide->next(channel.tvg_id);
    if (value.empty()) value = guide->next(channel.tvg_name);
    if (value.empty()) value = guide->next(channel.name);
    return value;
}

std::string loadTextSource(const std::string& rawSource) {
    const std::string source = cleanSource(rawSource);
    if (source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0) {
        return HttpClient{}.get(source);
    }
    std::ifstream input(source, std::ios::binary);
    if (!input) throw std::runtime_error("Could not open playlist source");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

bool resolveXtreamFromSettings(const Settings& settings, XtreamSource& out) {
    if (settings.has_xtream_account()) {
        out = XtreamParser::normalize_account(
            settings.xtream_server, settings.xtream_username, settings.xtream_password);
        if (out.valid()) return true;
    }
    if (!settings.playlist_source.empty() && XtreamParser::parse_source(settings.playlist_source, out)) {
        return out.valid();
    }
    return false;
}

brls::Label* label(const std::string& text, float size, NVGcolor color) {
    auto* value = new brls::Label();
    value->setText(text);
    value->setFontSize(size);
    value->setTextColor(color);
    return value;
}

void card(brls::View* view, NVGcolor color = PANEL, float radius = 18) {
    view->setBackgroundColor(color);
    view->setCornerRadius(radius);
}

class LogoLoader {
public:
    using Completion = std::function<void(const std::string&, size_t)>;
    static LogoLoader& instance() {
        static LogoLoader loader;
        return loader;
    }

    void request(std::string url, Completion done) {
        if (url.empty()) {
            done({}, 0);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = cache.find(url);
            if (it != cache.end()) {
                done(it->second, it->second.size());
                return;
            }
            jobs.push({std::move(url), std::move(done)});
        }
        wake.notify_one();
    }

    ~LogoLoader() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        wake.notify_all();
        for (auto& worker : workers) {
            if (worker.joinable()) worker.join();
        }
    }

private:
    struct Job {
        std::string url;
        Completion done;
    };

    LogoLoader() {
        for (int i = 0; i < 4; ++i) workers.emplace_back([this] { run(); });
    }

    void run() {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [this] { return stopping || !jobs.empty(); });
                if (stopping) return;
                job = std::move(jobs.front());
                jobs.pop();
            }
            std::string bytes;
            try {
                bytes = HttpClient{}.get(job.url, 10);
                if (bytes.size() > 1024 * 1024) bytes.clear();
            } catch (...) {
                bytes.clear();
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!bytes.empty()) {
                    if (cache.size() >= 160) cache.clear();
                    cache[job.url] = bytes;
                }
            }
            job.done(bytes, bytes.size());
        }
    }

    std::mutex mutex;
    std::condition_variable wake;
    std::queue<Job> jobs;
    std::unordered_map<std::string, std::string> cache;
    bool stopping = false;
    std::vector<std::thread> workers;
};

class VideoView final : public brls::View {
public:
    explicit VideoView(Player* player) : player(player) {}
    ~VideoView() override {
        if (texture) nvgDeleteImage(brls::Application::getNVGContext(), texture);
    }

    void draw(NVGcontext* vg, float x, float y, float w, float h,
              brls::Style, brls::FrameContext*) override {
        nvgBeginPath(vg);
        nvgRect(vg, x, y, w, h);
        nvgFillColor(vg, nvgRGB(4, 9, 19));
        nvgFill(vg);

        if (player->copy_frame(lastFrameSeq, cachedFrame)) {
            if (cachedFrame.pixels.empty() || cachedFrame.width <= 0 || cachedFrame.height <= 0) {
                if (texture) {
                    nvgDeleteImage(vg, texture);
                    texture = 0;
                    textureWidth = 0;
                    textureHeight = 0;
                }
            } else if (!texture || textureWidth != cachedFrame.width || textureHeight != cachedFrame.height) {
                if (texture) nvgDeleteImage(vg, texture);
                texture = nvgCreateImageRGBA(vg, cachedFrame.width, cachedFrame.height, 0, cachedFrame.pixels.data());
                textureWidth = cachedFrame.width;
                textureHeight = cachedFrame.height;
            } else {
                nvgUpdateImage(vg, texture, cachedFrame.pixels.data());
            }
        }

        if (!texture || textureWidth <= 0 || textureHeight <= 0) {
            const float cx = x + w / 2.0f;
            const float cy = y + h / 2.0f - 12.0f;
            nvgBeginPath(vg);
            nvgCircle(vg, cx, cy, 42.0f);
            nvgFillColor(vg, nvgRGBA(29, 211, 242, 38));
            nvgFill(vg);
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - 11.0f, cy - 18.0f);
            nvgLineTo(vg, cx + 22.0f, cy);
            nvgLineTo(vg, cx - 11.0f, cy + 18.0f);
            nvgClosePath(vg);
            nvgFillColor(vg, CYAN);
            nvgFill(vg);
            return;
        }

        const float fw = static_cast<float>(textureWidth);
        const float fh = static_cast<float>(textureHeight);
        const float frameAspect = fw / fh;
        const float targetAspect = w / h;
        const auto aspect = player->aspect();

        float dw = w;
        float dh = h;
        if (aspect == Player::Aspect::Fill) {
            const float scale = std::max(w / fw, h / fh);
            dw = fw * scale;
            dh = fh * scale;
        } else {
            float desiredAspect = frameAspect;
            if (aspect == Player::Aspect::SixteenByNine) desiredAspect = 16.0f / 9.0f;
            else if (aspect == Player::Aspect::FourByThree) desiredAspect = 4.0f / 3.0f;
            if (desiredAspect > targetAspect) {
                dw = w;
                dh = w / desiredAspect;
            } else {
                dh = h;
                dw = h * desiredAspect;
            }
        }
        const float dx = x + (w - dw) / 2.0f;
        const float dy = y + (h - dh) / 2.0f;

        nvgSave(vg);
        nvgIntersectScissor(vg, x, y, w, h);
        nvgBeginPath(vg);
        nvgRect(vg, dx, dy, dw, dh);
        nvgFillPaint(vg, nvgImagePattern(vg, dx, dy, dw, dh, 0, texture, 1.0f));
        nvgFill(vg);
        nvgRestore(vg);
    }

private:
    Player* player;
    Player::Frame cachedFrame;
    std::uint64_t lastFrameSeq = 0;
    int texture = 0;
    int textureWidth = 0;
    int textureHeight = 0;
};

class PlaybackActivity final : public brls::Activity {
public:
    PlaybackActivity(Player* player, EpgGuide* guide, std::vector<Channel> items, size_t position)
        : player(player), guide(guide), items(std::move(items)), position(position) {}

    ~PlaybackActivity() override {
        alive->store(false);
        brls::cancelDelay(hideTimer);
        brls::cancelDelay(tickTimer);
    }

    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setWidth(1280);
        root->setHeight(720);
        root->setBackgroundColor(nvgRGB(0, 0, 0));
        root->setFocusable(true);
        root->setHideHighlight(true);

        video = new VideoView(player);
        video->setWidth(1280);
        video->setHeight(720);
        root->addView(video);

        // Center status / error overlay
        statusBanner = new brls::Box(brls::Axis::ROW);
        statusBanner->setPositionType(brls::PositionType::ABSOLUTE);
        statusBanner->setPositionLeft(240);
        statusBanner->setPositionTop(390);
        statusBanner->setWidth(800);
        statusBanner->setPadding(12, 22, 12, 22);
        statusBanner->setJustifyContent(brls::JustifyContent::CENTER);
        card(statusBanner, nvgRGBA(9, 16, 32, 220), 14);
        statusText = label("Connecting to stream...", 18, WHITE);
        statusText->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        statusBanner->addView(statusText);
        root->addView(statusBanner);

        // Subtitle overlay
        subtitleBox = new brls::Box(brls::Axis::ROW);
        subtitleBox->setPositionType(brls::PositionType::ABSOLUTE);
        subtitleBox->setPositionLeft(120);
        subtitleBox->setPositionBottom(160);
        subtitleBox->setWidth(1040);
        subtitleBox->setPadding(10, 20, 10, 20);
        subtitleBox->setJustifyContent(brls::JustifyContent::CENTER);
        card(subtitleBox, nvgRGBA(4, 9, 19, 205), 10);
        subtitleLabel = label("", 22, WHITE);
        subtitleLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        subtitleBox->addView(subtitleLabel);
        subtitleBox->setVisibility(brls::Visibility::GONE);
        root->addView(subtitleBox);

        // Bottom OSD bar
        bar = new brls::Box(brls::Axis::COLUMN);
        bar->setWidth(1280);
        bar->setHeight(92);
        bar->setPositionType(brls::PositionType::ABSOLUTE);
        bar->setPositionBottom(58);
        bar->setPadding(10, 28, 10, 28);
        bar->setBackgroundColor(nvgRGBA(9, 16, 32, 235));

        auto* topRow = new brls::Box(brls::Axis::ROW);
        topRow->setAlignItems(brls::AlignItems::CENTER);
        topRow->setHeight(34);
        name = label("", 21, WHITE);
        name->setGrow(1);
        name->setSingleLine(true);
        topRow->addView(name);
        timeLabel = label("", 16, GOLD);
        timeLabel->setWidth(240);
        timeLabel->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        topRow->addView(timeLabel);
        bar->addView(topRow);

        program = label("Guide unavailable", 15, CYAN);
        program->setHeight(24);
        program->setSingleLine(true);
        bar->addView(program);

        // VOD progress bar track
        progressTrack = new brls::Box(brls::Axis::ROW);
        progressTrack->setWidth(1224);
        progressTrack->setHeight(6);
        progressTrack->setMarginTop(6);
        progressTrack->setCornerRadius(3);
        progressTrack->setBackgroundColor(SOFT);
        progressFill = new brls::Box(brls::Axis::ROW);
        progressFill->setWidth(0);
        progressFill->setHeight(6);
        progressFill->setCornerRadius(3);
        progressFill->setBackgroundColor(CYAN);
        progressTrack->addView(progressFill);
        progressTrack->setVisibility(brls::Visibility::GONE);
        bar->addView(progressTrack);
        root->addView(bar);

        bottomBar = new brls::BottomBar();
        bottomBar->setWidth(1280);
        bottomBar->setHeight(58);
        bottomBar->setPositionType(brls::PositionType::ABSOLUTE);
        bottomBar->setPositionBottom(0);
        root->addView(bottomBar);

        root->registerAction("Pause", brls::BUTTON_A, [this](brls::View*) {
            player->toggle_pause();
            updateStatusText();
            showControls();
            return true;
        });
        root->registerAction("Previous", brls::BUTTON_UP, [this](brls::View*) { zap(-1); return true; }, true, true);
        root->registerAction("Next", brls::BUTTON_DOWN, [this](brls::View*) { zap(1); return true; }, true, true);
        root->registerAction("Previous", brls::BUTTON_LB, [this](brls::View*) { zap(-1); return true; }, true, true);
        root->registerAction("Next", brls::BUTTON_RB, [this](brls::View*) { zap(1); return true; }, true, true);
        root->registerAction("Seek -15s", brls::BUTTON_LEFT, [this](brls::View*) {
            if (player->seekable()) {
                player->seek_relative(-15.0);
                showControls();
            }
            return true;
        }, true, true);
        root->registerAction("Seek +15s / Aspect", brls::BUTTON_RIGHT, [this](brls::View*) {
            if (player->seekable()) {
                player->seek_relative(15.0);
                showControls();
            } else {
                cycleAspect();
            }
            return true;
        }, true, true);
        root->registerAction("Seek -60s", brls::BUTTON_LT, [this](brls::View*) {
            if (player->seekable()) {
                player->seek_relative(-60.0);
                showControls();
            }
            return true;
        }, true, true);
        root->registerAction("Seek +60s", brls::BUTTON_RT, [this](brls::View*) {
            if (player->seekable()) {
                player->seek_relative(60.0);
                showControls();
            }
            return true;
        }, true, true);
        root->registerAction("Aspect ratio", brls::BUTTON_BACK, [this](brls::View*) {
            cycleAspect();
            return true;
        }, true);
        root->registerAction("Audio", brls::BUTTON_X, [this](brls::View*) {
            player->next_audio_track();
            updateTechnicalInfo();
            showControls();
            return true;
        }, true);
        root->registerAction("Subtitles", brls::BUTTON_Y, [this](brls::View*) {
            player->next_subtitle_track();
            updateTechnicalInfo();
            showControls();
            return true;
        }, true);
        root->registerAction("Controls", brls::BUTTON_START, [this](brls::View*) {
            showControls();
            return true;
        });
        root->registerAction("Back", brls::BUTTON_B, [this](brls::View*) {
            player->stop();
            brls::Application::popActivity(brls::TransitionAnimation::FADE);
            return true;
        });

        playCurrent();
        showControls();
        scheduleTick();
        return root;
    }

private:
    void cycleAspect() {
        auto next = static_cast<int>(player->aspect()) + 1;
        if (next > static_cast<int>(Player::Aspect::Fill)) next = 0;
        player->set_aspect(static_cast<Player::Aspect>(next));
        updateTechnicalInfo();
        showControls();
    }

    void zap(int direction) {
        if (items.size() <= 1) return;
        if (direction < 0) position = position == 0 ? items.size() - 1 : position - 1;
        else position = (position + 1) % items.size();
        playCurrent();
        showControls();
    }

    void playCurrent() {
        if (items.empty() || position >= items.size()) return;
        const auto& selected = items[position];
        std::string title = selected.name;
        if (selected.kind == MediaKind::Episode && selected.season_number > 0 && selected.episode_number > 0) {
            char prefix[24];
            std::snprintf(prefix, sizeof(prefix), "S%02dE%02d  ", selected.season_number, selected.episode_number);
            title = std::string(prefix) + title;
        }
        name->setText(title);
        if (selected.is_vod()) {
            std::string sub = selected.group;
            if (!selected.duration.empty()) {
                if (!sub.empty()) sub += "     |     ";
                sub += selected.duration;
            }
            if (sub.empty()) sub = "Left/Right: Seek 15s   |   ZL/ZR: Seek 60s   |   -: Aspect";
            program->setText(sub);
            progressTrack->setVisibility(brls::Visibility::VISIBLE);
            timeLabel->setText("00:00");
        } else {
            const std::string now = guideNow(guide, selected);
            const std::string next = guideNext(guide, selected);
            program->setText(now.empty() ? "Guide unavailable"
                                         : "Now: " + now + (next.empty() ? "" : "     |     Next: " + next));
            progressTrack->setVisibility(brls::Visibility::GONE);
            timeLabel->setText("LIVE");
        }
        statusText->setText("Connecting to stream...");
        statusText->setTextColor(WHITE);
        statusBanner->setVisibility(brls::Visibility::VISIBLE);
        player->load(selected.url, selected.user_agent, selected.referrer, selected.is_vod());
    }

    void updateTechnicalInfo() {
        static const char* aspects[] = {"Auto", "16:9", "4:3", "Fill"};
        const auto index = static_cast<int>(player->aspect());
        program->setText("Audio: " + player->audio_track() + "     |     Subs: " +
                         player->subtitle_track() + "     |     Aspect: " + aspects[index]);
    }

    void updateStatusText() {
        const std::string err = player->last_error();
        if (!err.empty()) {
            statusText->setText("Playback error: " + err);
            statusText->setTextColor(CORAL);
            statusBanner->setVisibility(brls::Visibility::VISIBLE);
            return;
        }
        if (player->paused()) {
            statusText->setText("Paused — Press A to resume");
            statusText->setTextColor(GOLD);
            statusBanner->setVisibility(brls::Visibility::VISIBLE);
            return;
        }
        if (!player->active()) {
            statusText->setText("Stream ended");
            statusText->setTextColor(MUTED);
            statusBanner->setVisibility(brls::Visibility::VISIBLE);
            return;
        }
        const auto f = player->frame();
        if (f.pixels.empty()) {
            statusText->setText("Buffering stream...");
            statusText->setTextColor(CYAN);
            statusBanner->setVisibility(brls::Visibility::VISIBLE);
        } else {
            statusBanner->setVisibility(brls::Visibility::GONE);
        }
    }

    void scheduleTick() {
        auto guard = alive;
        tickTimer = brls::delay(250, [this, guard] {
            if (!guard->load()) return;
            updateStatusText();

            const std::string sub = player->subtitle_text();
            if (!sub.empty()) {
                subtitleLabel->setText(sub);
                subtitleBox->setVisibility(brls::Visibility::VISIBLE);
            } else {
                subtitleBox->setVisibility(brls::Visibility::GONE);
            }

            if (player->seekable()) {
                const double pos = player->position_seconds();
                const double dur = player->duration_seconds();
                if (dur > 0.0) {
                    timeLabel->setText(formatDuration(pos) + " / " + formatDuration(dur));
                    const float ratio = static_cast<float>(std::clamp(pos / dur, 0.0, 1.0));
                    progressFill->setWidth(1224.0f * ratio);
                } else {
                    timeLabel->setText(formatDuration(pos));
                }
                progressTrack->setVisibility(brls::Visibility::VISIBLE);
            }

            scheduleTick();
        });
    }

    void showControls() {
        controlsVisible = true;
        bar->setVisibility(brls::Visibility::VISIBLE);
        bottomBar->setVisibility(brls::Visibility::VISIBLE);
        brls::cancelDelay(hideTimer);
        auto guard = alive;
        hideTimer = brls::delay(3500, [this, guard] {
            if (!guard->load()) return;
            controlsVisible = false;
            bar->setVisibility(brls::Visibility::GONE);
            bottomBar->setVisibility(brls::Visibility::GONE);
        });
    }

    Player* player;
    EpgGuide* guide;
    std::vector<Channel> items;
    size_t position;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    brls::Label* name = nullptr;
    brls::Label* timeLabel = nullptr;
    brls::Label* program = nullptr;
    brls::Label* statusText = nullptr;
    brls::Label* subtitleLabel = nullptr;
    VideoView* video = nullptr;
    brls::Box* bar = nullptr;
    brls::Box* statusBanner = nullptr;
    brls::Box* subtitleBox = nullptr;
    brls::Box* progressTrack = nullptr;
    brls::Box* progressFill = nullptr;
    brls::BottomBar* bottomBar = nullptr;
    bool controlsVisible = true;
    size_t hideTimer = 0;
    size_t tickTimer = 0;
};

class SeriesActivity final : public brls::Activity {
public:
    SeriesActivity(Player* player, EpgGuide* guide, XtreamSource xtream, Channel series,
                   std::set<std::string>* favorites)
        : player(player), guide(guide), xtream(std::move(xtream)), series(std::move(series)),
          favorites(favorites) {}

    ~SeriesActivity() override { alive->store(false); }

    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setBackgroundColor(INK);
        root->setPadding(26, 38, 18, 38);

        // Series header card
        auto* hero = new brls::Box(brls::Axis::ROW);
        hero->setHeight(176);
        hero->setPadding(14, 18, 14, 18);
        hero->setAlignItems(brls::AlignItems::CENTER);
        card(hero, PANEL, 16);

        if (!series.logo.empty()) {
            auto* poster = new brls::Image();
            poster->setWidth(104);
            poster->setHeight(148);
            poster->setCornerRadius(10);
            poster->setScalingType(brls::ImageScalingType::FIT);
            const std::string coverUrl = series.logo;
            poster->setImageAsync([coverUrl](auto done) {
                LogoLoader::instance().request(coverUrl, std::move(done));
            });
            hero->addView(poster);
        }

        auto* meta = new brls::Box(brls::Axis::COLUMN);
        meta->setGrow(1);
        meta->setMarginLeft(series.logo.empty() ? 4 : 18);
        titleLabel = label(series.name, 26, WHITE);
        titleLabel->setHeight(38);
        titleLabel->setSingleLine(true);
        meta->addView(titleLabel);

        std::string subtitle;
        if (!series.release_date.empty()) subtitle += series.release_date;
        if (!series.rating.empty()) {
            if (!subtitle.empty()) subtitle += "   •   ";
            subtitle += "Rating " + series.rating;
        }
        if (!series.genre.empty()) {
            if (!subtitle.empty()) subtitle += "   •   ";
            subtitle += series.genre;
        }
        metaLabel = label(subtitle.empty() ? series.group : subtitle, 15, CYAN);
        metaLabel->setHeight(26);
        metaLabel->setSingleLine(true);
        meta->addView(metaLabel);

        plotLabel = label(series.plot.empty() ? "Loading series details..." : series.plot, 15, MUTED);
        plotLabel->setMarginTop(6);
        plotLabel->setWidth(980);
        plotLabel->setHeight(78);
        meta->addView(plotLabel);
        hero->addView(meta);
        root->addView(hero);

        // Season bar
        auto* seasonRow = new brls::Box(brls::Axis::ROW);
        seasonRow->setHeight(56);
        seasonRow->setMarginTop(14);
        seasonRow->setAlignItems(brls::AlignItems::CENTER);
        seasonBar = new brls::Box(brls::Axis::ROW);
        seasonBar->setGrow(1);
        seasonRow->addView(seasonBar);
        episodeCount = label("Loading...", 14, MUTED);
        episodeCount->setWidth(160);
        episodeCount->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        seasonRow->addView(episodeCount);
        root->addView(seasonRow);

        // Episodes scrolling list
        auto* scroll = new brls::ScrollingFrame();
        scroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        scroll->setScrollingIndicatorVisible(true);
        scroll->setGrow(1);
        scroll->setMarginTop(8);
        episodeList = new brls::Box(brls::Axis::COLUMN);
        episodeList->setPadding(0, 8, 4, 0);
        scroll->setContentView(episodeList);
        root->addView(scroll);

        auto* bottomBar = new brls::BottomBar();
        bottomBar->setHeight(54);
        root->addView(bottomBar);

        root->registerAction("Back", brls::BUTTON_B, [](brls::View*) {
            brls::Application::popActivity(brls::TransitionAnimation::FADE);
            return true;
        });
        root->registerAction("Previous season", brls::BUTTON_LB, [this](brls::View*) {
            switchSeason(-1);
            return true;
        }, true, true);
        root->registerAction("Next season", brls::BUTTON_RB, [this](brls::View*) {
            switchSeason(1);
            return true;
        }, true, true);

        loadSeriesInfo();
        return root;
    }

private:
    void loadSeriesInfo() {
        auto guard = alive;
        const std::string url = xtream.api_url("get_series_info", "series_id=" + url_encode(series.series_id));
        const XtreamSource src = xtream;
        const std::string fallbackTitle = series.name;
        std::thread([this, guard, url, src, fallbackTitle] {
            SeriesInfo parsed;
            std::string error;
            try {
                const std::string body = HttpClient{}.get(url, 30);
                parsed = XtreamParser::parse_series_info(body, src, fallbackTitle);
            } catch (const std::exception& ex) {
                error = ex.what();
            }
            brls::sync([this, guard, parsed = std::move(parsed), error = std::move(error)]() mutable {
                if (!guard->load()) return;
                if (!error.empty()) {
                    episodeCount->setText("Error");
                    plotLabel->setText("Could not load episodes: " + error);
                    return;
                }
                info = std::move(parsed);
                if (!info.title.empty()) titleLabel->setText(info.title);
                if (!info.plot.empty()) plotLabel->setText(info.plot);
                else if (series.plot.empty()) plotLabel->setText("No synopsis available.");
                selectedSeason = 0;
                rebuildSeasons();
                rebuildEpisodes();
            });
        }).detach();
    }

    void switchSeason(int direction) {
        if (info.seasons.empty()) return;
        if (direction < 0) selectedSeason = selectedSeason == 0 ? info.seasons.size() - 1 : selectedSeason - 1;
        else selectedSeason = (selectedSeason + 1) % info.seasons.size();
        rebuildSeasons();
        rebuildEpisodes();
    }

    void rebuildSeasons() {
        seasonBar->clearViews();
        const size_t maxButtons = std::min<size_t>(info.seasons.size(), 8);
        size_t start = 0;
        if (info.seasons.size() > maxButtons && selectedSeason >= maxButtons) {
            start = selectedSeason - maxButtons + 1;
        }
        for (size_t i = start; i < std::min(info.seasons.size(), start + maxButtons); ++i) {
            const auto& season = info.seasons[i];
            auto* b = new brls::Button();
            b->setText(season.name.empty() ? ("Season " + std::to_string(season.number)) : season.name);
            b->setFontSize(15);
            b->setHeight(42);
            b->setMarginRight(8);
            b->setPadding(0, 14, 0, 14);
            b->setCornerRadius(10);
            const bool active = i == selectedSeason;
            b->setBackgroundColor(active ? CYAN : SOFT);
            b->setTextColor(active ? INK : WHITE);
            b->registerAction("Select season", brls::BUTTON_A, [this, i](brls::View*) {
                selectedSeason = i;
                rebuildSeasons();
                rebuildEpisodes();
                return true;
            });
            seasonBar->addView(b);
        }
    }

    void rebuildEpisodes() {
        episodeList->clearViews();
        if (info.seasons.empty() || selectedSeason >= info.seasons.size()) {
            episodeCount->setText("0 EPISODES");
            auto* empty = label("No episodes found for this series.", 17, MUTED);
            empty->setMarginTop(16);
            episodeList->addView(empty);
            return;
        }

        const auto& episodes = info.seasons[selectedSeason].episodes;
        episodeCount->setText(std::to_string(episodes.size()) +
                              (episodes.size() == 1 ? " EPISODE" : " EPISODES"));

        for (size_t i = 0; i < episodes.size(); ++i) {
            const auto& ep = episodes[i];
            const bool fav = favorites && favorites->count(ep.url) > 0;
            auto* row = new brls::Box(brls::Axis::ROW);
            row->setHeight(58);
            row->setMarginBottom(6);
            row->setPadding(6, 16, 6, 14);
            row->setAlignItems(brls::AlignItems::CENTER);
            card(row);

            char badgeText[20];
            std::snprintf(badgeText, sizeof(badgeText), "S%02dE%02d",
                          ep.season_number > 0 ? ep.season_number : info.seasons[selectedSeason].number,
                          ep.episode_number > 0 ? ep.episode_number : static_cast<int>(i + 1));
            auto* badge = label(badgeText, 14, CYAN);
            badge->setWidth(86);
            row->addView(badge);

            auto* epInfo = new brls::Box(brls::Axis::COLUMN);
            epInfo->setGrow(1);
            auto* epTitle = label(std::string(fav ? "\u2665  " : "") + ep.name, 17, fav ? CORAL : WHITE);
            epTitle->setSingleLine(true);
            epInfo->addView(epTitle);
            if (!ep.plot.empty()) {
                auto* epPlot = label(ep.plot, 13, MUTED);
                epPlot->setSingleLine(true);
                epInfo->addView(epPlot);
            }
            row->addView(epInfo);

            if (!ep.duration.empty()) {
                auto* dur = label(ep.duration, 14, MUTED);
                dur->setWidth(110);
                dur->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
                row->addView(dur);
            }

            row->setFocusable(true);
            row->setHighlightCornerRadius(12);
            row->setHighlightPadding(2);
            row->registerAction("Play episode", brls::BUTTON_A, [this, i](brls::View*) {
                const auto& eps = info.seasons[selectedSeason].episodes;
                brls::Application::pushActivity(
                    new PlaybackActivity(player, guide, eps, i),
                    brls::TransitionAnimation::NONE);
                return true;
            });
            row->registerAction("Favorite", brls::BUTTON_Y, [this, i](brls::View*) {
                if (!favorites) return true;
                const auto& url = info.seasons[selectedSeason].episodes[i].url;
                if (!favorites->insert(url).second) favorites->erase(url);
                Storage(kConfigDir).save_favorites(*favorites);
                rebuildEpisodes();
                return true;
            });
            episodeList->addView(row);
        }
    }

    Player* player;
    EpgGuide* guide;
    XtreamSource xtream;
    Channel series;
    std::set<std::string>* favorites;
    SeriesInfo info;
    size_t selectedSeason = 0;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    brls::Label* titleLabel = nullptr;
    brls::Label* metaLabel = nullptr;
    brls::Label* plotLabel = nullptr;
    brls::Label* episodeCount = nullptr;
    brls::Box* seasonBar = nullptr;
    brls::Box* episodeList = nullptr;
};

class SplashActivity final : public brls::Activity {
public:
    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setAlignItems(brls::AlignItems::CENTER);
        root->setJustifyContent(brls::JustifyContent::CENTER);
        root->setBackgroundColor(INK);
        auto* icon = new brls::Image();
        icon->setImageFromRes("img/app_logo.jpg");
        icon->setScalingType(brls::ImageScalingType::FIT);
        icon->setWidth(184);
        icon->setHeight(184);
        icon->setCornerRadius(38);
        root->addView(icon);
        auto* title = label("SwitchIPTV", 40, WHITE);
        title->setHeight(58);
        title->setMarginTop(24);
        root->addView(title);
        auto* subtitle = label("Live TV, Movies & Series on Switch.", 19, MUTED);
        subtitle->setHeight(30);
        root->addView(subtitle);
        return root;
    }
};

class MainActivity final : public brls::Activity {
public:
    enum class Section { Live, Movies, Series, Favorites };

    ~MainActivity() override {
        alive->store(false);
        player.stop();
    }

    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setBackgroundColor(INK);
        root->setPadding(24, 36, 20, 36);
        root->addView(buildHeader());
        auto* body = new brls::Box(brls::Axis::ROW);
        body->setGrow(1);
        body->setMarginTop(16);
        body->addView(buildSidebar());
        body->addView(buildContent());
        root->addView(body);

        root->registerAction("Source", brls::BUTTON_X, [this](brls::View*) { promptSourceChoice(); return true; });
        root->registerAction("Refresh", brls::BUTTON_START, [this](brls::View*) { refreshAll(); return true; });
        root->registerAction("Search", brls::BUTTON_BACK, [this](brls::View*) { promptSearch(); return true; });
        root->registerAction("Previous category", brls::BUTTON_LB, [this](brls::View*) { switchCategory(-1); return true; }, true, true);
        root->registerAction("Next category", brls::BUTTON_RB, [this](brls::View*) { switchCategory(1); return true; }, true, true);

        auto* nativeBar = new brls::BottomBar();
        nativeBar->setHeight(56);
        root->addView(nativeBar);

        refreshAll();
        return root;
    }

private:
    brls::View* buildHeader() {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setHeight(54);
        auto* icon = new brls::Image();
        icon->setImageFromRes("img/app_logo.jpg");
        icon->setScalingType(brls::ImageScalingType::FIT);
        icon->setWidth(46);
        icon->setHeight(46);
        icon->setCornerRadius(12);
        row->addView(icon);
        auto* title = label("SwitchIPTV", 29, WHITE);
        title->setWidth(210);
        title->setHeight(46);
        title->setMarginLeft(14);
        row->addView(title);
        auto* spacer = new brls::Box(brls::Axis::ROW);
        spacer->setGrow(1);
        row->addView(spacer);
        sectionBadge = label("LIVE TV", 14, CORAL);
        sectionBadge->setWidth(140);
        sectionBadge->setHeight(32);
        sectionBadge->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        row->addView(sectionBadge);
        return row;
    }

    brls::View* buildSidebar() {
        auto* side = new brls::Box(brls::Axis::COLUMN);
        side->setWidth(226);
        side->setPadding(12);
        side->setMarginRight(18);
        card(side);

        auto* heading = label("LIBRARY", 13, MUTED);
        heading->setHeight(30);
        heading->setMarginLeft(10);
        side->addView(heading);

        addSectionNav(side, "\u25b6  Live TV", Section::Live, CYAN);
        addSectionNav(side, "\u2605  Movies", Section::Movies, GOLD);
        addSectionNav(side, "\u25a4  Series", Section::Series, VIOLET);
        addSectionNav(side, "\u2665  Favorites", Section::Favorites, CORAL);

        heading = label("CATEGORIES", 13, MUTED);
        heading->setHeight(30);
        heading->setMarginTop(10);
        heading->setMarginLeft(10);
        side->addView(heading);

        auto* scroll = new brls::ScrollingFrame();
        scroll->setGrow(1);
        scroll->setScrollingIndicatorVisible(false);
        groups = new brls::Box(brls::Axis::COLUMN);
        scroll->setContentView(groups);
        side->addView(scroll);
        return side;
    }

    brls::View* buildContent() {
        auto* content = new brls::Box(brls::Axis::COLUMN);
        content->setGrow(1);

        auto* toolbar = new brls::Box(brls::Axis::ROW);
        toolbar->setHeight(70);
        toolbar->setPadding(10, 12, 10, 16);
        toolbar->setAlignItems(brls::AlignItems::CENTER);
        card(toolbar, SOFT);

        status = label("Preparing your library...", 16, MUTED);
        status->setGrow(1);
        status->setHeight(44);
        status->setSingleLine(true);
        toolbar->addView(status);

        addMenuButton(toolbar, "Search", [this] { promptSearch(); }, 94);
        sortButton = addMenuButton(toolbar, "Sort A-Z", [this] { toggleSort(); }, 104);
        addMenuButton(toolbar, "Refresh", [this] { refreshAll(); }, 100);
        addMenuButton(toolbar, "Xtream", [this] { promptXtreamAccount(); }, 96);
        addMenuButton(toolbar, "M3U", [this] { promptM3uPlaylist(); }, 74);
        addMenuButton(toolbar, "EPG", [this] { promptEpg(); }, 68);
        content->addView(toolbar);

        auto* listHead = new brls::Box(brls::Axis::ROW);
        listHead->setHeight(54);
        listHead->setAlignItems(brls::AlignItems::CENTER);
        listHead->setMarginTop(6);
        listTitle = label("All channels", 22, WHITE);
        listTitle->setGrow(1);
        listHead->addView(listTitle);
        channelCount = label("0 ITEMS", 14, MUTED);
        channelCount->setWidth(170);
        channelCount->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        listHead->addView(channelCount);
        content->addView(listHead);

        channels = new brls::ScrollingFrame();
        channels->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        channels->setScrollingIndicatorVisible(true);
        channels->setGrow(1);
        channelContent = new brls::Box(brls::Axis::COLUMN);
        channelContent->setPadding(0, 8, 4, 0);
        channels->setContentView(channelContent);
        content->addView(channels);
        return content;
    }

    template <typename Callback>
    brls::Button* addMenuButton(brls::Box* parent, const std::string& text, Callback callback, float width = 110) {
        auto* button = new brls::Button();
        button->setText(text);
        button->setFontSize(14);
        button->setTextColor(WHITE);
        button->setWidth(width);
        button->setHeight(46);
        button->setMarginLeft(8);
        button->setCornerRadius(11);
        button->setBackgroundColor(PANEL);
        button->registerAction(text, brls::BUTTON_A, [callback](brls::View*) {
            callback();
            return true;
        });
        parent->addView(button);
        return button;
    }

    void addSectionNav(brls::Box* parent, const std::string& text, Section target, NVGcolor accent) {
        auto* b = new brls::Button();
        b->setText(text);
        b->setFontSize(16);
        b->setTextColor(accent);
        b->setHeight(44);
        b->setMarginBottom(5);
        b->setCornerRadius(11);
        b->setBackgroundColor(SOFT);
        b->registerAction("Open", brls::BUTTON_A, [this, target](brls::View*) {
            selectSection(target);
            return true;
        });
        parent->addView(b);
    }

    void selectSection(Section target) {
        activeSection = target;
        selectedGroup.clear();
        displayLimit = 120;
        updateSectionBadge();

        if (target == Section::Movies && xtreamActive && !moviesLoaded && !moviesLoading) {
            loadXtreamSection(Section::Movies);
            return;
        }
        if (target == Section::Series && xtreamActive && !seriesLoaded && !seriesLoading) {
            loadXtreamSection(Section::Series);
            return;
        }
        rebuildGroups();
        rebuildList();
    }

    void updateSectionBadge() {
        if (!sectionBadge) return;
        switch (activeSection) {
            case Section::Live:
                sectionBadge->setText(xtreamActive ? "XTREAM LIVE" : "LIVE TV");
                sectionBadge->setTextColor(CORAL);
                break;
            case Section::Movies:
                sectionBadge->setText("MOVIES");
                sectionBadge->setTextColor(GOLD);
                break;
            case Section::Series:
                sectionBadge->setText("SERIES");
                sectionBadge->setTextColor(VIOLET);
                break;
            case Section::Favorites:
                sectionBadge->setText("FAVORITES");
                sectionBadge->setTextColor(CORAL);
                break;
        }
    }

    void refreshAll() {
        const uint64_t gen = ++loadGeneration;
        Storage storage(kConfigDir);
        const Settings settings = storage.load_settings();
        favorites = storage.load_favorites();
        hiddenGroups = settings.hidden_groups;

        livePlaylist = {};
        moviesPlaylist = {};
        seriesPlaylist = {};
        moviesLoaded = false;
        seriesLoaded = false;
        moviesLoading = false;
        seriesLoading = false;
        xtreamActive = false;
        xtreamSource = {};
        selectedGroup.clear();
        displayLimit = 120;

        if (channelContent) channelContent->clearViews();
        if (groups) groups->clearViews();

        XtreamSource resolved;
        if (resolveXtreamFromSettings(settings, resolved)) {
            xtreamActive = true;
            xtreamSource = resolved;
            updateSectionBadge();
            status->setText("Connecting to Xtream server...");
            listTitle->setText("Loading Xtream library...");
            channelCount->setText("...");

            auto guard = alive;
            std::thread([this, guard, gen, resolved, settings] {
                Playlist live;
                std::string error;
                std::string accountBadge;
                try {
                    // Validate credentials / fetch account info when server supports it.
                    try {
                        const auto acctJson = HttpClient{}.get(resolved.api_url(), 20);
                        const auto info = XtreamParser::parse_account_info(acctJson);
                        if (!info.authenticated && !info.message.empty()) {
                            throw std::runtime_error(info.message);
                        }
                        if (!info.status.empty()) accountBadge = " (" + info.status + ")";
                    } catch (const std::runtime_error& ex) {
                        const std::string msg = ex.what();
                        if (msg.find("auth") != std::string::npos || msg.find("Auth") != std::string::npos ||
                            msg.find("HTTP 401") != std::string::npos || msg.find("HTTP 403") != std::string::npos) {
                            throw;
                        }
                    }

                    std::unordered_map<std::string, std::string> liveCats;
                    try {
                        liveCats = XtreamParser::parse_categories(
                            HttpClient{}.get(resolved.api_url("get_live_categories"), 25));
                    } catch (...) {
                    }
                    const std::string liveJson = HttpClient{}.get(resolved.api_url("get_live_streams"), 40);
                    const std::string title = (settings.playlist_name.empty() ? "Xtream" : settings.playlist_name) + accountBadge;
                    live = XtreamParser::parse_live(liveJson, resolved, title, liveCats);
                } catch (const std::exception& ex) {
                    error = ex.what();
                }

                brls::sync([this, guard, gen, live = std::move(live), error = std::move(error), settings]() mutable {
                    if (!guard->load() || gen != loadGeneration.load()) return;
                    if (!error.empty()) {
                        status->setText("Could not load Xtream: " + error);
                        listTitle->setText("Check your Xtream account");
                        channelCount->setText("0 ITEMS");
                        addEmpty("Could not connect to Xtream server", error);
                        return;
                    }
                    livePlaylist = std::move(live);
                    const std::string epgUrl = settings.epg_source.empty() ? livePlaylist.epg_url : settings.epg_source;
                    epg.load_async(epgUrl);
                    if (activeSection == Section::Movies || activeSection == Section::Series) {
                        loadXtreamSection(activeSection);
                    } else {
                        rebuildGroups();
                        rebuildList();
                    }
                });
            }).detach();
            return;
        }

        updateSectionBadge();
        if (settings.playlist_source.empty()) {
            status->setText("Add an M3U playlist or Xtream account to get started.");
            listTitle->setText("Your library is empty");
            channelCount->setText("0 ITEMS");
            addEmpty("Start by adding an M3U playlist or Xtream account",
                     "Select Xtream or M3U above, or press X.");
            return;
        }

        status->setText("Loading playlist...");
        listTitle->setText("Loading channels...");
        channelCount->setText("...");

        auto guard = alive;
        std::thread([this, guard, gen, settings] {
            Playlist combined;
            combined.name = settings.playlist_name;
            std::string error;
            try {
                auto appendOne = [&](const std::string& src) {
                    XtreamSource x;
                    if (XtreamParser::parse_source(src, x)) {
                        std::unordered_map<std::string, std::string> cats;
                        try { cats = XtreamParser::parse_categories(HttpClient{}.get(x.api_url("get_live_categories"), 20)); } catch (...) {}
                        auto part = XtreamParser::parse_live(HttpClient{}.get(x.api_url("get_live_streams"), 35), x, settings.playlist_name, cats);
                        if (combined.epg_url.empty()) combined.epg_url = part.epg_url;
                        combined.channels.insert(combined.channels.end(), part.channels.begin(), part.channels.end());
                        return;
                    }
                    auto part = M3uParser::parse(loadTextSource(src), settings.playlist_name);
                    if (combined.epg_url.empty()) combined.epg_url = part.epg_url;
                    combined.channels.insert(combined.channels.end(), part.channels.begin(), part.channels.end());
                };
                appendOne(settings.playlist_source);
                for (const auto& extra : settings.additional_sources) {
                    if (!extra.empty()) appendOne(extra);
                }
            } catch (const std::exception& ex) {
                error = ex.what();
            }

            brls::sync([this, guard, gen, combined = std::move(combined), error = std::move(error), settings]() mutable {
                if (!guard->load() || gen != loadGeneration.load()) return;
                if (!error.empty()) {
                    status->setText("Could not load playlist: " + error);
                    listTitle->setText("Check your provider");
                    channelCount->setText("0 ITEMS");
                    addEmpty("Could not load playlist", error);
                    return;
                }
                livePlaylist = std::move(combined);
                const std::string epgUrl = settings.epg_source.empty() ? livePlaylist.epg_url : settings.epg_source;
                epg.load_async(epgUrl);
                rebuildGroups();
                rebuildList();
            });
        }).detach();
    }

    void loadXtreamSection(Section section) {
        if (!xtreamActive || !xtreamSource.valid()) return;
        const bool isMovies = section == Section::Movies;
        if (isMovies) moviesLoading = true;
        else seriesLoading = true;

        const uint64_t gen = loadGeneration.load();
        const XtreamSource src = xtreamSource;
        status->setText(isMovies ? "Loading movies from Xtream..." : "Loading series from Xtream...");
        listTitle->setText(isMovies ? "Loading movies..." : "Loading series...");
        channelCount->setText("...");
        if (channelContent) channelContent->clearViews();
        if (groups) groups->clearViews();

        auto guard = alive;
        std::thread([this, guard, gen, src, isMovies] {
            Playlist result;
            std::string error;
            try {
                std::unordered_map<std::string, std::string> cats;
                try {
                    cats = XtreamParser::parse_categories(
                        HttpClient{}.get(src.api_url(isMovies ? "get_vod_categories" : "get_series_categories"), 25));
                } catch (...) {
                }
                const std::string body = HttpClient{}.get(
                    src.api_url(isMovies ? "get_vod_streams" : "get_series"), 45);
                result = isMovies
                    ? XtreamParser::parse_vod(body, src, "Movies", cats)
                    : XtreamParser::parse_series(body, src, "Series", cats);
            } catch (const std::exception& ex) {
                error = ex.what();
            }

            brls::sync([this, guard, gen, isMovies, result = std::move(result), error = std::move(error)]() mutable {
                if (!guard->load() || gen != loadGeneration.load()) return;
                if (isMovies) moviesLoading = false;
                else seriesLoading = false;

                if (!error.empty()) {
                    status->setText(std::string("Could not load ") + (isMovies ? "movies: " : "series: ") + error);
                    listTitle->setText(isMovies ? "Movies unavailable" : "Series unavailable");
                    channelCount->setText("0 ITEMS");
                    addEmpty("Request failed", error);
                    return;
                }
                if (isMovies) {
                    moviesPlaylist = std::move(result);
                    moviesLoaded = true;
                } else {
                    seriesPlaylist = std::move(result);
                    seriesLoaded = true;
                }
                if ((isMovies && activeSection == Section::Movies) ||
                    (!isMovies && activeSection == Section::Series) ||
                    activeSection == Section::Favorites) {
                    rebuildGroups();
                    rebuildList();
                }
            });
        }).detach();
    }

    void promptSourceChoice() {
        auto* dialog = new brls::Dialog("Choose how to add your IPTV source:");
        dialog->addButton("Xtream Account", [this] {
            brls::delay(100, [this] { promptXtreamAccount(); });
        });
        dialog->addButton("M3U Playlist", [this] {
            brls::delay(100, [this] { promptM3uPlaylist(); });
        });
        dialog->open();
    }

    void promptM3uPlaylist() {
        Storage storage(kConfigDir);
        auto current = storage.load_settings();
        brls::Application::getImeManager()->openForText([this, current](std::string source) mutable {
            source = cleanSource(std::move(source));
            if (source.empty()) return;
            XtreamSource parsed;
            if (XtreamParser::parse_source(source, parsed)) {
                current.xtream_server = parsed.base_url;
                current.xtream_username = parsed.username;
                current.xtream_password = parsed.password;
                current.playlist_source.clear();
            } else {
                current.playlist_source = std::move(source);
                current.xtream_server.clear();
                current.xtream_username.clear();
                current.xtream_password.clear();
            }
            Storage(kConfigDir).save_settings(current);
            activeSection = Section::Live;
            refreshAll();
        }, "Add M3U playlist", "Enter an M3U/M3U8 URL or an sdmc:/ path", 2047, current.playlist_source);
    }

    void promptXtreamAccount() {
        Storage storage(kConfigDir);
        auto current = storage.load_settings();
        auto guard = alive;
        brls::Application::getImeManager()->openForText([this, guard, current](std::string server) mutable {
            if (!guard->load()) return;
            server = cleanSource(std::move(server));
            if (server.empty()) return;

            // If user pasted a complete xtream://, get.php, or player_api.php URL, save immediately.
            XtreamSource parsed;
            if (XtreamParser::parse_source(server, parsed)) {
                current.xtream_server = parsed.base_url;
                current.xtream_username = parsed.username;
                current.xtream_password = parsed.password;
                current.playlist_source.clear();
                Storage(kConfigDir).save_settings(current);
                activeSection = Section::Live;
                refreshAll();
                return;
            }

            current.xtream_server = std::move(server);
            brls::delay(120, [this, guard, current]() mutable {
                if (!guard->load()) return;
                brls::Application::getImeManager()->openForText([this, guard, current](std::string user) mutable {
                    if (!guard->load()) return;
                    user = cleanSource(std::move(user));
                    if (user.empty()) return;
                    current.xtream_username = std::move(user);
                    brls::delay(120, [this, guard, current]() mutable {
                        if (!guard->load()) return;
                        brls::Application::getImeManager()->openForText([this, guard, current](std::string pass) mutable {
                            if (!guard->load()) return;
                            pass = cleanSource(std::move(pass));
                            if (pass.empty()) return;
                            const auto normalized = XtreamParser::normalize_account(
                                current.xtream_server, current.xtream_username, pass);
                            current.xtream_server = normalized.base_url;
                            current.xtream_username = normalized.username;
                            current.xtream_password = normalized.password;
                            current.playlist_source.clear();
                            Storage(kConfigDir).save_settings(current);
                            activeSection = Section::Live;
                            refreshAll();
                        }, "Xtream Account (3/3)", "Enter your Xtream password", 255, current.xtream_password);
                    });
                }, "Xtream Account (2/3)", "Enter your Xtream username", 255, current.xtream_username);
            });
        }, "Xtream Account (1/3)", "Server URL (e.g. http://host:8080) or full Xtream URL", 511, current.xtream_server);
    }

    void promptSearch() {
        brls::Application::getImeManager()->openForText([this](std::string value) {
            searchQuery = cleanSource(std::move(value));
            displayLimit = 120;
            rebuildList();
        }, "Search", "Leave empty to show everything", 80, searchQuery);
    }

    void promptEpg() {
        Storage storage(kConfigDir);
        auto current = storage.load_settings();
        brls::Application::getImeManager()->openForText([this, current](std::string source) mutable {
            current.epg_source = cleanSource(std::move(source));
            Storage(kConfigDir).save_settings(current);
            const std::string effective = current.epg_source.empty() ? livePlaylist.epg_url : current.epg_source;
            epg.load_async(effective);
            status->setText(effective.empty() ? "EPG cleared" : "Refreshing EPG...");
        }, "Programme guide", "Enter an XMLTV or XMLTV.GZ URL (empty = auto)", 2047, current.epg_source);
    }

    std::vector<Channel> sourceItemsForSection() const {
        if (activeSection == Section::Live) return livePlaylist.channels;
        if (activeSection == Section::Movies) return moviesPlaylist.channels;
        if (activeSection == Section::Series) return seriesPlaylist.channels;
        // Favorites across Live, Movies, and Series
        std::vector<Channel> combined;
        for (const auto& c : livePlaylist.channels) if (favorites.count(c.url)) combined.push_back(c);
        for (const auto& c : moviesPlaylist.channels) if (favorites.count(c.url)) combined.push_back(c);
        for (const auto& c : seriesPlaylist.channels) if (favorites.count(c.url)) combined.push_back(c);
        return combined;
    }

    void switchCategory(int direction) {
        if (categoryKeys.empty()) return;
        auto it = std::find(categoryKeys.begin(), categoryKeys.end(), selectedGroup);
        size_t pos = it == categoryKeys.end() ? 0 : static_cast<size_t>(it - categoryKeys.begin());
        if (direction < 0) pos = pos == 0 ? categoryKeys.size() - 1 : pos - 1;
        else pos = (pos + 1) % categoryKeys.size();
        selectedGroup = categoryKeys[pos];
        displayLimit = 120;
        rebuildList();
    }

    void addEmpty(const std::string& headline, const std::string& detail) {
        auto* box = new brls::Box(brls::Axis::COLUMN);
        box->setPadding(18, 24, 18, 24);
        box->setHeight(112);
        card(box);
        auto* title = label(headline, 19, WHITE);
        title->setHeight(36);
        box->addView(title);
        auto* help = label(detail, 15, MUTED);
        help->setHeight(32);
        box->addView(help);
        channelContent->addView(box);
    }

    void rebuildGroups() {
        groups->clearViews();
        categoryKeys = {""};
        if (activeSection == Section::Favorites) return;

        const auto items = sourceItemsForSection();
        std::set<std::string> seen;
        addGroupButton("All categories", "");
        for (const auto& item : items) {
            if (!item.group.empty() && !hiddenGroups.count(item.group) && seen.insert(item.group).second) {
                categoryKeys.push_back(item.group);
                addGroupButton(item.group, item.group);
            }
        }
    }

    void addGroupButton(const std::string& title, const std::string& key) {
        auto* b = new brls::Button();
        b->setText(title);
        b->setFontSize(15);
        b->setTextColor(selectedGroup == key ? CYAN : WHITE);
        b->setHeight(42);
        b->setMarginBottom(4);
        b->setCornerRadius(10);
        b->setBackgroundColor(PANEL);
        b->registerAction("Open category", brls::BUTTON_A, [this, key](brls::View*) {
            selectedGroup = key;
            displayLimit = 120;
            rebuildList();
            return true;
        });
        groups->addView(b);
    }

    void toggleSort() {
        sortAscending = !sortAscending;
        if (sortButton) sortButton->setText(sortAscending ? "Sort A-Z" : "Sort Z-A");
        rebuildList();
    }

    void rebuildList() {
        if (!channelContent) return;
        channelContent->clearViews();

        if ((activeSection == Section::Movies || activeSection == Section::Series) && !xtreamActive) {
            const std::string what = activeSection == Section::Movies ? "Movies" : "Series";
            listTitle->setText(what);
            channelCount->setText("0 ITEMS");
            status->setText("Sign in with an Xtream account to browse " + toLowerCopy(what) + ".");
            addEmpty(what + " requires an Xtream account",
                     "Select Xtream above (or press X) and enter your server, username, and password.");
            return;
        }

        const auto allItems = sourceItemsForSection();
        const std::string queryLower = toLowerCopy(searchQuery);
        visibleItems.clear();
        for (const auto& item : allItems) {
            if (activeSection != Section::Favorites) {
                if (hiddenGroups.count(item.group)) continue;
                if (!selectedGroup.empty() && item.group != selectedGroup) continue;
            }
            if (!queryLower.empty() && toLowerCopy(item.name).find(queryLower) == std::string::npos) {
                continue;
            }
            visibleItems.push_back(item);
        }

        std::stable_sort(visibleItems.begin(), visibleItems.end(), [this](const Channel& a, const Channel& b) {
            const std::string left = toLowerCopy(a.name);
            const std::string right = toLowerCopy(b.name);
            return sortAscending ? left < right : left > right;
        });

        const size_t rendered = std::min(displayLimit, visibleItems.size());
        for (size_t position = 0; position < rendered; ++position) {
            const auto& item = visibleItems[position];
            const bool fav = favorites.count(item.url) > 0;
            auto* row = new brls::Box(brls::Axis::ROW);
            row->setHeight(60);
            row->setMarginBottom(5);
            row->setPadding(5, 16, 5, 12);
            row->setAlignItems(brls::AlignItems::CENTER);
            card(row);

            if (!item.logo.empty()) {
                auto* logo = new brls::Image();
                logo->setWidth(48);
                logo->setHeight(48);
                logo->setCornerRadius(8);
                logo->setScalingType(brls::ImageScalingType::FIT);
                const std::string logoUrl = item.logo;
                logo->setImageAsync([logoUrl](auto done) {
                    LogoLoader::instance().request(logoUrl, std::move(done));
                });
                row->addView(logo);
            }

            std::string subline;
            if (item.kind == MediaKind::Live) {
                const std::string currentProgram = guideNow(&epg, item);
                if (!currentProgram.empty()) subline = "Now: " + currentProgram;
            } else {
                if (!item.rating.empty()) subline += "★ " + item.rating;
                if (!item.release_date.empty()) {
                    if (!subline.empty()) subline += "  •  ";
                    subline += item.release_date;
                }
                if (!item.genre.empty()) {
                    if (!subline.empty()) subline += "  •  ";
                    subline += item.genre;
                }
                if (subline.empty() && item.kind == MediaKind::Series) subline = "Open seasons & episodes";
            }

            auto* info = new brls::Box(brls::Axis::COLUMN);
            info->setGrow(1);
            info->setHeight(48);
            info->setMarginLeft(item.logo.empty() ? 2 : 14);
            auto* itemName = label(std::string(fav ? "\u2665  " : "") + item.name, 17, fav ? CORAL : WHITE);
            itemName->setHeight(subline.empty() ? 48 : 27);
            itemName->setSingleLine(true);
            info->addView(itemName);
            if (!subline.empty()) {
                auto* sub = label(subline, 13, item.kind == MediaKind::Live ? MUTED : CYAN);
                sub->setHeight(21);
                sub->setSingleLine(true);
                info->addView(sub);
            }
            row->addView(info);

            auto* group = label(item.group, 14, MUTED);
            group->setWidth(210);
            group->setHeight(42);
            group->setSingleLine(true);
            group->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
            row->addView(group);

            row->setFocusable(true);
            row->setHighlightCornerRadius(12);
            row->setHighlightPadding(2);
            row->registerAction(item.kind == MediaKind::Series ? "Episodes" : "Watch", brls::BUTTON_A,
                                [this, position](brls::View*) {
                if (position >= visibleItems.size()) return true;
                const auto& chosen = visibleItems[position];
                if (chosen.kind == MediaKind::Series) {
                    status->setText("Opening " + chosen.name + "...");
                    brls::Application::pushActivity(
                        new SeriesActivity(&player, &epg, xtreamSource, chosen, &favorites),
                        brls::TransitionAnimation::FADE);
                } else {
                    status->setText("Opening " + chosen.name + "...");
                    brls::Application::pushActivity(
                        new PlaybackActivity(&player, &epg, visibleItems, position),
                        brls::TransitionAnimation::NONE);
                }
                return true;
            });
            row->registerAction("Favorite", brls::BUTTON_Y, [this, position](brls::View*) {
                if (position >= visibleItems.size()) return true;
                const auto& url = visibleItems[position].url;
                if (!favorites.insert(url).second) favorites.erase(url);
                Storage(kConfigDir).save_favorites(favorites);
                rebuildList();
                return true;
            });
            channelContent->addView(row);
        }

        if (rendered < visibleItems.size()) {
            auto* more = new brls::Button();
            more->setText("Show 120 more (" + std::to_string(visibleItems.size() - rendered) + " remaining)");
            more->setFontSize(16);
            more->setTextColor(CYAN);
            more->setHeight(52);
            more->setMarginBottom(6);
            more->setCornerRadius(12);
            more->setBackgroundColor(PANEL);
            more->registerAction("Load more", brls::BUTTON_A, [this](brls::View*) {
                displayLimit += 120;
                rebuildList();
                return true;
            });
            channelContent->addView(more);
        }

        const size_t count = visibleItems.size();
        std::string heading;
        std::string unit;
        if (activeSection == Section::Favorites) {
            heading = "Your favorites";
            unit = count == 1 ? " FAVORITE" : " FAVORITES";
        } else if (activeSection == Section::Movies) {
            heading = selectedGroup.empty() ? "All movies" : selectedGroup;
            unit = count == 1 ? " MOVIE" : " MOVIES";
        } else if (activeSection == Section::Series) {
            heading = selectedGroup.empty() ? "All series" : selectedGroup;
            unit = count == 1 ? " SERIES" : " SERIES";
        } else {
            heading = selectedGroup.empty() ? "All channels" : selectedGroup;
            unit = count == 1 ? " CHANNEL" : " CHANNELS";
        }
        if (!searchQuery.empty()) heading += " — \"" + searchQuery + "\"";
        listTitle->setText(heading);
        channelCount->setText(std::to_string(count) + unit);
        status->setText(livePlaylist.name.empty() ? "Library ready" : livePlaylist.name);
        if (!count) {
            addEmpty("Nothing to show here",
                     searchQuery.empty() ? "Try another category or refresh your source."
                                         : "No matches for \"" + searchQuery + "\". Press Minus to clear search.");
        }
    }

    Player player{nullptr};
    EpgGuide epg;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<uint64_t> loadGeneration{0};

    brls::Label* sectionBadge = nullptr;
    brls::Label* status = nullptr;
    brls::Label* listTitle = nullptr;
    brls::Label* channelCount = nullptr;
    brls::Button* sortButton = nullptr;
    brls::Box* groups = nullptr;
    brls::Box* channelContent = nullptr;
    brls::ScrollingFrame* channels = nullptr;

    Section activeSection = Section::Live;
    bool xtreamActive = false;
    bool moviesLoaded = false;
    bool seriesLoaded = false;
    bool moviesLoading = false;
    bool seriesLoading = false;
    XtreamSource xtreamSource;

    Playlist livePlaylist;
    Playlist moviesPlaylist;
    Playlist seriesPlaylist;
    std::vector<Channel> visibleItems;
    std::vector<std::string> categoryKeys;
    std::set<std::string> favorites;
    std::set<std::string> hiddenGroups;
    std::string selectedGroup;
    std::string searchQuery;
    size_t displayLimit = 120;
    bool sortAscending = true;
};

} // namespace

int main() {
    if (!brls::Application::init()) return 1;
    brls::Application::createWindow("SwitchIPTV");
    brls::Application::setGlobalQuit(true);
    brls::Application::pushActivity(new SplashActivity(), brls::TransitionAnimation::NONE);
    const auto started = std::chrono::steady_clock::now();
    bool launched = false;
    while (brls::Application::mainLoop()) {
        if (!launched && std::chrono::steady_clock::now() - started > std::chrono::milliseconds(1250)) {
            launched = true;
            // Never leave Borealis without an activity between frames. Popping the
            // splash first can terminate the application loop before its callback
            // gets a chance to install the main screen on Switch.
            brls::Application::pushActivity(new MainActivity(), brls::TransitionAnimation::FADE);
        }
    }
    return 0;
}
