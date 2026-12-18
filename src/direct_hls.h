#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <map>
#include "direct_video.h"
#include "hls_relay.h"

class AudioDecoder;
class HlsAudioDecoder;

struct DirectSegment {
    std::string url;
    int64_t start_ns;
    int64_t duration_ns;
    HlsRange range;
    unsigned init = 0, period = 0;
};
struct DirectInitSegment { std::string url; HlsRange range; };

struct DirectPlaylist {
    std::vector<std::string> variants;
    // DEV FCUP probe: video URI -> selected external audio playlist URI.
    std::map<std::string,std::string> separate_audio;
    std::string diagnostic_tag;
    std::vector<DirectSegment> segments;
    std::vector<DirectInitSegment> maps;
    int64_t duration_ns = 0;
};

// Only authenticated HTTPS child playlists can use the larger VOD budget.
inline size_t direct_playlist_limit(const std::string& url, bool authenticated_child) {
    return authenticated_child && url.compare(0,8,"https://")==0 ? 2*1024*1024 : 256*1024;
}

bool direct_mp4_init_is_av1(const std::string& init);
DirectError direct_parse_playlist(const std::string& text, const std::string& base, DirectPlaylist& playlist,
                                 bool authenticated_child=false);

struct DirectAccessUnit {
    std::vector<uint8_t> data;
    int64_t pts_ns = 0;
    int64_t dts_ns = 0;
    int64_t duration_ns = 0;
    bool video = false;
};

// Larger pictures use the UHD policy even if only one dimension exceeds HD.
constexpr int direct_hevc_max_width = 3840, direct_hevc_max_height = 2160;
constexpr double direct_hevc_uhd_max_fps = 30.0;
constexpr bool direct_hevc_uhd(int width, int height) { return width > 1920 || height > 1080; }

struct DirectDemuxedSegment {
    std::vector<DirectAccessUnit> packets;
    int width = 0;
    int height = 0;
    int aac_sample_rate = 0;
    int aac_channels = 0;
    int64_t first_video_dts_ns = 0;
    int64_t last_video_dts_ns = 0;
    int64_t first_video_pts_ns = 0, last_video_pts_ns = 0, video_decode_end_ns = 0;
    int64_t video_tick_ns = 0, mp4_decode_start_ns = 0, mp4_decode_end_ns = 0;
    int64_t mp4_dts_offset_ns = 0, mp4_pts_offset_ns = 0;
    int video_track = 0, video_timebase_num = 0, video_timebase_den = 0;
    int64_t skipped_ns = 0;
    size_t bytes = 0;
    const char* container = "unknown";
    const char* pixel_format = "unknown";
    const char* video_codec_name = "unknown";
    const char* audio_codec_name = "none";
    const char* audio_fallback = nullptr;
    bool hevc = false;
    int hevc_rap = -1;
    int source_width = 0, source_height = 0;
    int hevc_tier = -1, hevc_chroma = -1, hevc_luma_depth = 0, hevc_chroma_depth = 0;
    int color_primaries = -1, color_transfer = -1, color_matrix = -1;
    int input_fps_milli = 0;
    const char* timestamp_problem = "none";
    int probe_score = 0, video_codec = -1, audio_codec = -1, h264_profile = 0, h264_level = 0;
    unsigned video_packets = 0, audio_packets = 0, reordered = 0, tied_dts = 0, inferred_dts = 0;
    unsigned aac_without_pcm = 0;
    unsigned audio_input_packets=0, audio_frames=0, audio_decoded_packets=0;
    unsigned ffmpeg_timestamp_warnings = 0;
    unsigned tracks = 0, fragments = 0;
    size_t first_pcm_bytes = 0;
    bool idr = false, starts_with_idr = false, sps_pps = false;
};

DirectError direct_demux_segment(const std::string& data, const std::string& init, const std::atomic<bool>& cancelled,
                                AudioDecoder& aac,HlsAudioDecoder& audio,int width,int height,
                                bool mute,bool drain,bool continuing_init,DirectDemuxedSegment& segment, bool audio_only=false, int64_t audio_anchor_ns=0, bool pes_video=false);
// Install before starting playback threads. Unrelated FFmpeg logs retain the default callback.
void direct_hls_log_setup();
