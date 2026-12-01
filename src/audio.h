#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>
struct AVCodecContext;
struct SwrContext;
struct AVFrame;
struct AVPacket;
class AudioDecoder {
public:
    AudioDecoder()=default;
    AudioDecoder(const AudioDecoder&)=delete;
    AudioDecoder& operator=(const AudioDecoder&)=delete;
    ~AudioDecoder();
    bool decode(unsigned codec, std::vector<uint8_t>& payload);
    bool decode_adts(const uint8_t *data, size_t size, std::vector<uint8_t>& pcm);
    void reset();
private:
    bool decode_packet(unsigned codec, const uint8_t *data, size_t size, std::vector<uint8_t>& pcm);
    bool configure(unsigned codec);
    unsigned codec_ = 0;
    AVPacket* packet_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVCodecContext *context_ = nullptr;
    SwrContext *resampler_ = nullptr;
};

#ifdef UXAIR_DIRECT_BUILD
struct AVStream;
struct HlsPcm {
    std::vector<uint8_t> data;
    int64_t time_ns=0;
};

// Owns a single HLS audio track and its sample clock on the download worker.
// AAC and RAOP continue to use AudioDecoder.
class HlsAudioDecoder {
public:
    static constexpr int max_frame_samples = 8192;
    ~HlsAudioDecoder();
    HlsAudioDecoder()=default;
    HlsAudioDecoder(const HlsAudioDecoder&)=delete;
    HlsAudioDecoder& operator=(const HlsAudioDecoder&)=delete;
    const char* decode(const AVStream&,const AVPacket*,std::vector<HlsPcm>&);
    void reset();
    int rate=0, channels=0;
    unsigned frames=0;
private:
    AVCodecContext* context_=nullptr;
    SwrContext* resampler_=nullptr;
    int format_=-1;
    uint64_t channel_mask_=0;
    int64_t origin_=0, input_samples_=0, output_samples_=0;
    bool clock_started_=false;
};
#endif
