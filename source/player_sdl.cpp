#include "player.hpp"

#include <SDL2/SDL.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <thread>

namespace {

std::string ffmpeg_error(int code) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
    av_strerror(code, message.data(), message.size());
    return message.data();
}

AVCodecContext* open_decoder(AVFormatContext* input, int stream_index) {
    if (stream_index < 0) return nullptr;
    const AVCodecParameters* parameters = input->streams[stream_index]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(parameters->codec_id);
    if (!codec) return nullptr;
    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (!context) return nullptr;
    if (avcodec_parameters_to_context(context, parameters) < 0 || avcodec_open2(context, codec, nullptr) < 0) {
        avcodec_free_context(&context);
        return nullptr;
    }
    return context;
}

int interrupt_io(void* opaque) {
    return static_cast<std::atomic<bool>*>(opaque)->load() ? 1 : 0;
}

std::int64_t clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string stream_label(AVStream* stream, const char* fallback, int number) {
    AVDictionaryEntry* title = av_dict_get(stream->metadata, "title", nullptr, 0);
    AVDictionaryEntry* language = av_dict_get(stream->metadata, "language", nullptr, 0);
    std::string label = title && title->value ? title->value
                        : (language && language->value ? language->value : fallback);
    return label + " " + std::to_string(number);
}

std::string clean_subtitle_text(std::string text) {
    // Strip ASS dialogue prefix (9 comma-separated fields) when present.
    std::size_t p = 0;
    int commas = 0;
    for (; commas < 9; ++commas) {
        p = text.find(',', p);
        if (p == std::string::npos) break;
        ++p;
    }
    if (commas == 9 && p > 0) text.erase(0, p);

    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '{') {
            const auto end = text.find('}', i);
            if (end != std::string::npos) {
                text.erase(i, end - i + 1);
                continue;
            }
        }
        if (text[i] == '<') {
            const auto end = text.find('>', i);
            if (end != std::string::npos && end - i < 48) {
                text.erase(i, end - i + 1);
                continue;
            }
        }
        if (i + 1 < text.size() && text[i] == '\\' && (text[i + 1] == 'N' || text[i + 1] == 'n')) {
            text.replace(i, 2, "\n");
            ++i;
            continue;
        }
        ++i;
    }
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) {
        text.pop_back();
    }
    return text;
}

} // namespace

namespace switchiptv {

Player::Player(SDL_Renderer* renderer) : renderer_(renderer) {
    avformat_network_init();
}

Player::~Player() {
    stop();
    if (texture_) SDL_DestroyTexture(texture_);
    avformat_network_deinit();
}

void Player::set_error(const std::string& message) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    last_error_ = message;
}

std::string Player::last_error() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return last_error_;
}

std::string Player::audio_track() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const int pos = requested_audio_.load();
    return pos >= 0 && pos < static_cast<int>(audio_tracks_.size()) ? audio_tracks_[pos].label : "No audio";
}

std::string Player::subtitle_track() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const int pos = requested_subtitle_.load();
    return pos >= 0 && pos < static_cast<int>(subtitle_tracks_.size()) ? subtitle_tracks_[pos].label : "Off";
}

std::string Player::subtitle_text() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return clock_ms() < subtitle_until_ms_ ? subtitle_text_ : std::string{};
}

Player::Frame Player::frame() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return Frame{pixels_, frame_width_, frame_height_};
}

bool Player::copy_frame(std::uint64_t& last_sequence, Frame& out) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (pixels_.empty() || frame_width_ <= 0 || frame_height_ <= 0) {
        if (last_sequence != 0) {
            out.pixels.clear();
            out.width = 0;
            out.height = 0;
            last_sequence = 0;
            return true;
        }
        return false;
    }
    if (frame_sequence_ == last_sequence) return false;
    out.pixels = pixels_;
    out.width = frame_width_;
    out.height = frame_height_;
    last_sequence = frame_sequence_;
    return true;
}

void Player::next_audio_track() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!audio_tracks_.empty()) {
        requested_audio_ = (requested_audio_.load() + 1) % static_cast<int>(audio_tracks_.size());
    }
}

void Player::next_subtitle_track() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (subtitle_tracks_.empty()) return;
    const int next = requested_subtitle_.load() + 1;
    requested_subtitle_ = next >= static_cast<int>(subtitle_tracks_.size()) ? -1 : next;
    subtitle_text_.clear();
}

void Player::seek_to(double seconds) {
    if (!active_.load() || !seekable_.load()) return;
    const double dur = duration_seconds_.load();
    double target = std::max(0.0, seconds);
    if (dur > 0.0) target = std::min(target, std::max(0.0, dur - 1.0));
    seek_target_.store(target);
    seek_pending_.store(true);
}

void Player::seek_relative(double delta_seconds) {
    if (!active_.load() || !seekable_.load()) return;
    const double base = seek_pending_.load() ? seek_target_.load() : position_seconds_.load();
    seek_to(base + delta_seconds);
}

void Player::close_audio() {
    std::lock_guard<std::mutex> lock(audio_mutex_);
    if (audio_device_) {
        SDL_ClearQueuedAudio(audio_device_);
        SDL_CloseAudioDevice(audio_device_);
        audio_device_ = 0;
    }
}

void Player::load(const std::string& url, const std::string& agent, const std::string& referrer, bool is_vod) {
    if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) == 0 && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        set_error("Could not initialize audio");
        active_ = false;
        return;
    }
    stop();
    stop_requested_ = false;
    active_ = true;
    paused_ = false;
    seekable_ = is_vod;
    position_seconds_ = 0.0;
    duration_seconds_ = 0.0;
    seek_pending_ = false;
    seek_target_ = 0.0;
    set_error({});
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        audio_tracks_.clear();
        subtitle_tracks_.clear();
        subtitle_text_.clear();
        pixels_.clear();
        frame_width_ = 0;
        frame_height_ = 0;
        frame_ready_ = false;
        frame_sequence_ = 0;
    }
    requested_audio_ = 0;
    requested_subtitle_ = -1;
    worker_ = std::thread(&Player::decode, this, url, agent, referrer, is_vod);
}

void Player::stop() {
    stop_requested_ = true;
    paused_ = false;
    seek_pending_ = false;
    if (worker_.joinable()) worker_.join();
    close_audio();
    active_ = false;
}

void Player::toggle_pause() {
    if (!active_) return;
    const bool now_paused = !paused_.load();
    paused_ = now_paused;
    std::lock_guard<std::mutex> lock(audio_mutex_);
    if (audio_device_) SDL_PauseAudioDevice(audio_device_, now_paused ? 1 : 0);
}

void Player::render(const SDL_Rect& destination) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (pixels_.empty() || frame_width_ <= 0 || frame_height_ <= 0 || destination.w <= 0 || destination.h <= 0) {
        return;
    }
    int texture_width = 0, texture_height = 0;
    if (texture_) SDL_QueryTexture(texture_, nullptr, nullptr, &texture_width, &texture_height);
    if (!texture_ || texture_width != frame_width_ || texture_height != frame_height_) {
        if (texture_) SDL_DestroyTexture(texture_);
        texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
                                     frame_width_, frame_height_);
    }
    if (!texture_) return;
    if (frame_ready_) {
        SDL_UpdateTexture(texture_, nullptr, pixels_.data(), frame_width_ * 4);
        frame_ready_ = false;
    }

    SDL_Rect source{0, 0, frame_width_, frame_height_};
    SDL_Rect target = destination;
    const float frame_aspect = static_cast<float>(frame_width_) / static_cast<float>(frame_height_);
    const float target_aspect = static_cast<float>(destination.w) / static_cast<float>(destination.h);

    if (aspect_ == Aspect::Fill) {
        if (frame_aspect > target_aspect) {
            source.w = std::clamp(static_cast<int>(frame_height_ * target_aspect), 1, frame_width_);
            source.x = (frame_width_ - source.w) / 2;
        } else {
            source.h = std::clamp(static_cast<int>(frame_width_ / target_aspect), 1, frame_height_);
            source.y = (frame_height_ - source.h) / 2;
        }
    } else {
        float desired_aspect = frame_aspect;
        if (aspect_ == Aspect::SixteenByNine) desired_aspect = 16.0f / 9.0f;
        else if (aspect_ == Aspect::FourByThree) desired_aspect = 4.0f / 3.0f;

        if (desired_aspect > target_aspect) {
            target.h = std::clamp(static_cast<int>(destination.w / desired_aspect), 1, destination.h);
            target.y = destination.y + (destination.h - target.h) / 2;
        } else {
            target.w = std::clamp(static_cast<int>(destination.h * desired_aspect), 1, destination.w);
            target.x = destination.x + (destination.w - target.w) / 2;
        }
    }
    SDL_RenderCopy(renderer_, texture_, &source, &target);
}

void Player::decode(std::string url, std::string agent, std::string referrer, bool is_vod) {
    AVFormatContext* input = avformat_alloc_context();
    if (!input) {
        set_error("Not enough memory for FFmpeg");
        active_ = false;
        return;
    }
    input->interrupt_callback = {interrupt_io, &stop_requested_};
    AVDictionary* options = nullptr;
    av_dict_set(&options, "timeout", "30000000", 0);
    av_dict_set(&options, "rw_timeout", "30000000", 0);
    const std::string effective_agent = agent.empty() ? "VLC/3.0.21 LibVLC/3.0.21" : agent;
    av_dict_set(&options, "user_agent", effective_agent.c_str(), 0);
    if (!referrer.empty()) av_dict_set(&options, "referer", referrer.c_str(), 0);
    av_dict_set(&options, "reconnect", "1", 0);
    av_dict_set(&options, "reconnect_streamed", "1", 0);
    if (!is_vod) av_dict_set(&options, "reconnect_at_eof", "1", 0);
    av_dict_set(&options, "reconnect_delay_max", "5", 0);

    int rc = avformat_open_input(&input, url.c_str(), nullptr, &options);
    av_dict_free(&options);
    if (rc >= 0) rc = avformat_find_stream_info(input, nullptr);
    if (rc < 0) {
        if (!stop_requested_) set_error(ffmpeg_error(rc));
        avformat_close_input(&input);
        active_ = false;
        return;
    }

    const double total_duration = (input->duration != AV_NOPTS_VALUE && input->duration > 0)
        ? static_cast<double>(input->duration) / static_cast<double>(AV_TIME_BASE)
        : 0.0;
    duration_seconds_.store(total_duration);
    seekable_.store(is_vod || total_duration > 0.0);

    const int video_stream = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    int audio_stream = av_find_best_stream(input, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    int subtitle_stream = -1;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        int audio_number = 1, subtitle_number = 1, best_audio_pos = 0;
        for (unsigned int i = 0; i < input->nb_streams; ++i) {
            if (input->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                if (static_cast<int>(i) == audio_stream) best_audio_pos = static_cast<int>(audio_tracks_.size());
                audio_tracks_.push_back({static_cast<int>(i), stream_label(input->streams[i], "Audio", audio_number++)});
            } else if (input->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                subtitle_tracks_.push_back({static_cast<int>(i), stream_label(input->streams[i], "Subtitles", subtitle_number++)});
            }
        }
        requested_audio_ = best_audio_pos;
    }

    AVCodecContext* video = open_decoder(input, video_stream);
    AVCodecContext* audio = open_decoder(input, audio_stream);
    AVCodecContext* subtitle = nullptr;
    if (!video && !audio) {
        set_error("The stream contains no compatible audio or video");
        avformat_close_input(&input);
        active_ = false;
        return;
    }

    SwsContext* scaler = nullptr;
    SwrContext* resampler = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    std::vector<std::uint8_t> rgba;
    std::vector<std::uint8_t> pcm;
    auto video_clock = std::chrono::steady_clock::now();
    double first_video_pts = -1.0;
    double last_video_pts = -1.0;

    while (!stop_requested_) {
        if (paused_) {
            const auto pause_start = std::chrono::steady_clock::now();
            while (paused_ && !stop_requested_ && !seek_pending_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            video_clock += (std::chrono::steady_clock::now() - pause_start);
            if (stop_requested_) break;
        }

        if (seek_pending_.exchange(false)) {
            const double target_sec = seek_target_.load();
            const std::int64_t target_ts = static_cast<std::int64_t>(target_sec * AV_TIME_BASE);
            if (av_seek_frame(input, -1, target_ts, AVSEEK_FLAG_BACKWARD) >= 0) {
                if (video) avcodec_flush_buffers(video);
                if (audio) avcodec_flush_buffers(audio);
                if (subtitle) avcodec_flush_buffers(subtitle);
                {
                    std::lock_guard<std::mutex> lock(audio_mutex_);
                    if (audio_device_) SDL_ClearQueuedAudio(audio_device_);
                }
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    subtitle_text_.clear();
                }
                first_video_pts = -1.0;
                last_video_pts = -1.0;
                position_seconds_.store(target_sec);
            }
        }

        const int read_rc = av_read_frame(input, packet);
        if (read_rc < 0) break;

        int wanted_audio = audio_stream, wanted_subtitle = -1;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            const int ap = requested_audio_.load(), sp = requested_subtitle_.load();
            if (ap >= 0 && ap < static_cast<int>(audio_tracks_.size())) wanted_audio = audio_tracks_[ap].stream_index;
            if (sp >= 0 && sp < static_cast<int>(subtitle_tracks_.size())) wanted_subtitle = subtitle_tracks_[sp].stream_index;
        }
        if (wanted_audio != audio_stream) {
            avcodec_free_context(&audio);
            swr_free(&resampler);
            close_audio();
            audio_stream = wanted_audio;
            audio = open_decoder(input, audio_stream);
        }
        if (wanted_subtitle != subtitle_stream) {
            avcodec_free_context(&subtitle);
            subtitle_stream = wanted_subtitle;
            subtitle = open_decoder(input, subtitle_stream);
            std::lock_guard<std::mutex> lock(state_mutex_);
            subtitle_text_.clear();
        }
        if (subtitle && packet->stream_index == subtitle_stream) {
            AVSubtitle decoded{};
            int got = 0;
            if (avcodec_decode_subtitle2(subtitle, &decoded, &got, packet) >= 0 && got) {
                std::string text;
                for (unsigned int i = 0; i < decoded.num_rects; ++i) {
                    const char* value = decoded.rects[i]->text ? decoded.rects[i]->text : decoded.rects[i]->ass;
                    if (value) {
                        const std::string cleaned = clean_subtitle_text(value);
                        if (!cleaned.empty()) {
                            if (!text.empty()) text += '\n';
                            text += cleaned;
                        }
                    }
                }
                if (!text.empty()) {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    subtitle_text_ = text;
                    subtitle_until_ms_ = clock_ms() + std::max(1500u, decoded.end_display_time);
                }
                avsubtitle_free(&decoded);
            }
            av_packet_unref(packet);
            continue;
        }

        AVCodecContext* decoder = packet->stream_index == video_stream ? video :
                                  packet->stream_index == audio_stream ? audio : nullptr;
        if (decoder && avcodec_send_packet(decoder, packet) >= 0) {
            while (!stop_requested_ && !seek_pending_ && avcodec_receive_frame(decoder, frame) >= 0) {
                if (decoder == video) {
                    scaler = sws_getCachedContext(scaler, frame->width, frame->height,
                        static_cast<AVPixelFormat>(frame->format), frame->width, frame->height,
                        AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    if (scaler) {
                        rgba.resize(static_cast<std::size_t>(frame->width) * frame->height * 4);
                        std::uint8_t* output[] = {rgba.data(), nullptr, nullptr, nullptr};
                        int strides[] = {frame->width * 4, 0, 0, 0};
                        sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, output, strides);
                        // NanoVG blends uploaded RGBA textures using their alpha channel.
                        // Some hardware decoders leave the converted alpha byte undefined,
                        // which made valid video frames render fully transparent on Switch.
                        for (std::size_t pixel = 3; pixel < rgba.size(); pixel += 4) {
                            rgba[pixel] = 255;
                        }
                        if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                            const double pts = frame->best_effort_timestamp *
                                               av_q2d(input->streams[video_stream]->time_base);
                            if (pts >= 0.0) position_seconds_.store(pts);
                            if (first_video_pts < 0.0 || (last_video_pts >= 0.0 && std::abs(pts - last_video_pts) > 5.0)) {
                                first_video_pts = pts;
                                video_clock = std::chrono::steady_clock::now();
                            }
                            last_video_pts = pts;
                            const auto due = video_clock + std::chrono::microseconds(
                                static_cast<long long>((pts - first_video_pts) * 1000000.0));
                            while (!stop_requested_ && !paused_ && !seek_pending_ &&
                                   std::chrono::steady_clock::now() < due) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                            }
                        }
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        pixels_.swap(rgba);
                        frame_width_ = frame->width;
                        frame_height_ = frame->height;
                        frame_ready_ = true;
                        ++frame_sequence_;
                    }
                } else if (decoder == audio) {
                    if (!video && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                        const double pts = frame->best_effort_timestamp *
                                           av_q2d(input->streams[audio_stream]->time_base);
                        if (pts >= 0.0) position_seconds_.store(pts);
                    }
                    if (!resampler) {
                        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
                        swr_alloc_set_opts2(&resampler, &stereo, AV_SAMPLE_FMT_S16, 48000,
                                            &frame->ch_layout, static_cast<AVSampleFormat>(frame->format),
                                            frame->sample_rate, 0, nullptr);
                        if (resampler && swr_init(resampler) < 0) swr_free(&resampler);
                        SDL_AudioSpec wanted{};
                        wanted.freq = 48000;
                        wanted.format = AUDIO_S16SYS;
                        wanted.channels = 2;
                        wanted.samples = 2048;
                        const unsigned int dev = SDL_OpenAudioDevice(nullptr, 0, &wanted, nullptr, 0);
                        {
                            std::lock_guard<std::mutex> lock(audio_mutex_);
                            audio_device_ = dev;
                            if (audio_device_) SDL_PauseAudioDevice(audio_device_, paused_.load() ? 1 : 0);
                        }
                    }
                    unsigned int dev = 0;
                    {
                        std::lock_guard<std::mutex> lock(audio_mutex_);
                        dev = audio_device_;
                    }
                    if (resampler && dev) {
                        const int samples = av_rescale_rnd(
                            swr_get_delay(resampler, frame->sample_rate) + frame->nb_samples,
                            48000, frame->sample_rate, AV_ROUND_UP);
                        pcm.resize(static_cast<std::size_t>(samples) * 2 * sizeof(std::int16_t));
                        std::uint8_t* output[] = {pcm.data()};
                        const int converted = swr_convert(resampler, output, samples,
                            const_cast<const std::uint8_t**>(frame->extended_data), frame->nb_samples);
                        if (converted > 0) {
                            std::lock_guard<std::mutex> lock(audio_mutex_);
                            if (audio_device_) {
                                SDL_QueueAudio(audio_device_, pcm.data(), converted * 2 * sizeof(std::int16_t));
                            }
                        }
                        while (!stop_requested_ && !seek_pending_) {
                            std::uint32_t queued = 0;
                            {
                                std::lock_guard<std::mutex> lock(audio_mutex_);
                                if (audio_device_) queued = SDL_GetQueuedAudioSize(audio_device_);
                            }
                            if (queued <= 48000 * 2 * sizeof(std::int16_t)) break;
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                    }
                }
                av_frame_unref(frame);
            }
        }
        av_packet_unref(packet);
    }

    av_packet_free(&packet);
    av_frame_free(&frame);
    sws_freeContext(scaler);
    swr_free(&resampler);
    avcodec_free_context(&video);
    avcodec_free_context(&audio);
    avcodec_free_context(&subtitle);
    avformat_close_input(&input);
    close_audio();
    active_ = false;
}

} // namespace switchiptv
