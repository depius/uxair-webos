#include "direct_bufferstream.h"
#include "audio.h"
#include "identity.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
constexpr int64_t second = 1000000000;
constexpr int64_t feed_lead = 300000000;
constexpr int64_t startup_timeout = 20 * second;
constexpr int64_t preroll_delay = 200000000;
constexpr int64_t preroll_duration = 2 * second;
constexpr int64_t feed_timeout = 5 * second;
constexpr int64_t frame_timeout = 8 * second;
constexpr int64_t startup_seek_quiet = 120000000;
constexpr int64_t startup_seek_max_wait = 400000000;
constexpr size_t preroll_bytes = 8 * 1024 * 1024;
enum Track { Video, Audio };
constexpr unsigned preroll_packets[] = {60, 100};

DirectError fetch_error(const HlsFetch& fetch) {
    if (fetch.cancelled) return DirectError::FetchCancelled;
    if (fetch.status==401) return DirectError::HttpUnauthorized;
    if (fetch.status==403) return DirectError::HttpForbidden;
    if (fetch.status==504) return DirectError::FetchTimeout;
    if (fetch.range_rejected) return DirectError::RangeResponse;
    return fetch.limit_exceeded ? DirectError::StreamLimit : DirectError::FetchFailed;
}

void log_segment(const DirectDemuxedSegment& media, DirectError result, size_t number) {
    std::fprintf(stderr, "[direct-hls] stage=%s segment=%zu reason=%s container=%s probe-score=%d "
        "video-codec=%d audio-codec=%d h264-profile=%d pixel-format=%s geometry=%dx%d aac-rate=%d aac-channels=%d "
        "video-packets=%u audio-packets=%u idr=%d first-idr=%d sps-pps=%d first-video-au=%d first-pcm-bytes=%zu aac-without-pcm=%u "
        "timestamps=%s timestamp-problem=%s pts-before-dts=%u tied-dts=%u inferred-first-dts=%u ffmpeg-timestamp-warnings=%u "
        "tracks=%u fragments=%u video-level=%d video-codec-id=%d video-codec-name=%s hevc-rap=%d "
        "source-geometry=%dx%d input-fps-milli=%d hevc-profile=%d hevc-tier=%d hevc-chroma=%d "
        "hevc-luma-depth=%d hevc-chroma-depth=%d color-primaries=%d color-transfer=%d color-matrix=%d normalized-bytes=%zu\n",
        media.container[0] == 'f' ? "fragment-demux" : "segment-demux",
        number, direct_error_name(result), media.container, media.probe_score, media.video_codec, media.audio_codec,
        media.h264_profile, media.pixel_format, media.width, media.height, media.aac_sample_rate, media.aac_channels,
        media.video_packets, media.audio_packets, int(media.idr), int(media.starts_with_idr), int(media.sps_pps),
        int(media.video_packets > 0), media.first_pcm_bytes, media.aac_without_pcm,
        result == DirectError::VideoTimestamp || result == DirectError::AudioTimestamp ? "invalid" :
            result == DirectError::None ? "valid" : "incomplete",
        media.timestamp_problem, media.reordered, media.tied_dts, media.inferred_dts, media.ffmpeg_timestamp_warnings,
        media.tracks, media.fragments, media.h264_level, media.video_codec, media.video_codec_name, media.hevc_rap,
        media.source_width,media.source_height,media.input_fps_milli,media.hevc?media.h264_profile:0,
        media.hevc_tier,media.hevc_chroma,media.hevc_luma_depth,media.hevc_chroma_depth,
        media.color_primaries,media.color_transfer,media.color_matrix,media.bytes);
}

bool drop_repeated_hevc_sample(DirectDemuxedSegment& media, const DirectAccessUnit& prior,
                               int64_t previous_decode_end, int64_t previous_source_end) {
    if (prior.data.empty() || media.video_packets<2 || media.first_video_dts_ns!=prior.dts_ns ||
        media.first_video_pts_ns!=prior.pts_ns || media.mp4_decode_start_ns>=previous_source_end) return false;
    auto& packets=media.packets;
    const auto video=[](const DirectAccessUnit& item) {return item.video;};
    const auto first=std::find_if(packets.begin(),packets.end(),video);
    const auto next=std::find_if(first+1,packets.end(),video);
    if(first->duration_ns!=prior.duration_ns || first->data!=prior.data ||
       std::abs(next->dts_ns-previous_decode_end)>media.video_tick_ns ||
       std::abs(media.mp4_decode_start_ns+first->duration_ns-previous_source_end)>media.video_tick_ns)
        return false;
    media.first_video_dts_ns=next->dts_ns;
    media.first_video_pts_ns=next->pts_ns;
    media.mp4_decode_start_ns=next->dts_ns-media.mp4_dts_offset_ns;
    media.starts_with_idr=false;
    media.bytes-=first->data.size();
    --media.video_packets;
    packets.erase(first);
    return true;
}

bool fcup_enabled() {
    const char* value = std::getenv("UXAIR_DIRECT_FCUP");
    return value && std::string(value) == "1";
}
}

DirectBufferstream::~DirectBufferstream() { close(); }

bool DirectBufferstream::open(const DirectCommand& play, int64_t now, DirectSession* session) {
    const auto prior_pause = pause_origin_;
    const auto known_duration=play.origin==DirectOrigin::SenderSeek && play.generation==play_.generation &&
        play.uri==play_.uri ? duration_ns_.load() : 0;
    const bool preserve_fcup=play.origin==DirectOrigin::SenderSeek &&
        play.generation==play_.generation && play.uri==play_.uri &&
        session && session==session_ && play.encrypted && direct_mlhls_uri(play.uri);
    const bool released = close(preserve_fcup);
    status_ = DirectSnapshot();
    status_.backend = DirectBackend::Bufferstream;
    status_.state = DirectState::Loading;
    status_.stage = DirectStage::ManifestFetch;
    status_.generation = play.generation;
    opened_at_ = now;
    if (!released) return fail(DirectError::CleanupFailed);
    if (!network_.begin(!play.encrypted)) return fail(DirectError::RelayStart);
    network_.set_request_origin(play.uri,play.generation);
    session_ = session;
    if (session && play.encrypted && direct_mlhls_uri(play.uri)) {
        const auto generation=play.generation;
        network_.sender_manifest = [this,session,generation](const std::string& url) {
            if(!direct_mlhls_uri(url)) return std::string();
            const auto prior=fcup_manifests_.find(url);
            if(prior!=fcup_manifests_.end()) {
                fprintf(stderr,"[fcup-cache] hit generation=%llu bytes=%zu\n",(unsigned long long)generation,prior->second.size());
                return prior->second;
            }
            auto manifest=session->sender_manifest(url,generation);
            size_t total=manifest.size();
            for(const auto& item:fcup_manifests_) total+=item.second.size();
            if(!manifest.empty() && fcup_manifests_.size()<32 && total<=2*1024*1024)
                fcup_manifests_.emplace(url,manifest);
            return manifest;
        };
    } else if (session && !play.encrypted && fcup_enabled()) {
        network_.sender_manifest = [session](const std::string& url) { return session->sender_manifest(url); };
    }
    if (play.generation != play_.generation || play.origin != DirectOrigin::SenderSeek)
        replacement_reported_ = false;
    if (play.generation!=play_.generation) exact_fallback_=false;
    play_ = play;
    ++decoder_generation_;
    paused_ = play.start_paused;
    pause_origin_ = !paused_ ? DirectOrigin::None :
        play.origin == DirectOrigin::SenderSeek ? prior_pause : DirectOrigin::InitialRate;
    fprintf(stderr, "[direct-session] stage=decoder-queued generation=%llu decoder=%llu reason=%s requested-rate=%d\n",
            (unsigned long long)play.generation,(unsigned long long)decoder_generation_,
            direct_origin_name(play.origin),int(!paused_));
    cancelled_ = false;
    finished_ = false;
    download_error_ = DirectError::None;
    download_stage_ = DirectStage::ManifestFetch;
    download_http_=0;
    download_codec_=download_container_="unknown";
    initial_target_selected_=initial_seek_set_=false;
    duration_ns_ = known_duration;
    segments_prepared_=video_demuxed_=audio_demuxed_=0;
    try {
        worker_ = std::thread(&DirectBufferstream::download, this, play);
    } catch (...) {
        close();
        return fail(DirectError::BufferstreamStart);
    }
    return true;
}

void DirectBufferstream::download(DirectCommand play) {
    try {
        std::vector<std::string> variants, attempted_media;
        std::map<std::string,std::string> split_audio;
        DirectError last_variant_error=DirectError::PlaylistVariant;
        for (size_t attempt=0; !attempt || attempt<variants.size(); ++attempt) {
            DirectPlaylist playlist;
            bool try_alternate=false;
            const auto retry_variant=[&](DirectError result,const char* codec) {
                last_variant_error=result;
                if(attempt+1>=variants.size()) return false;
                fprintf(stderr,"[direct-hls] stage=variant-fallback generation=%llu attempt=%zu remaining=%zu reason=%s codec=%s\n",
                        (unsigned long long)play.generation,attempt+1,variants.size()-attempt-1,
                        direct_error_name(result),codec);
                play.uri=variants[attempt+1];
                try_alternate=true;
                return true;
            };
            const auto retry_missing=[&](const HlsFetch& f,DirectError error) {
                // Only an explicit missing resource before the first queued job.
                // Do not probe alternate origins on auth, TLS or policy errors.
                return (f.status==404||f.status==410) && retry_variant(error,"not-probed");
            };
            for (unsigned level = 0; ; ++level) {
                download_stage_ = DirectStage::ManifestFetch;
                const bool child = play.encrypted && (level || attempt);
                const auto manifest = network_.fetch(play.uri,direct_playlist_limit(play.uri,child),
                                                     true,{},attempt?"alternate-media":level?"variant-media":"entry");
                if (cancelled_) return;
                download_http_=manifest.http_status;
                if (manifest.status != 200) {
                    const auto error=fetch_error(manifest);
                    if(retry_missing(manifest,error)) break;
                    download_error_=error; return;
                }
                download_stage_ = DirectStage::PlaylistParse;
                const auto parsed = direct_parse_playlist(manifest.data, manifest.url, playlist, child);
                const char* type = !playlist.variants.empty() || parsed == DirectError::PlaylistVariant ||
                    (level==0 && parsed==DirectError::VideoCodec) ? "master" :
                    !playlist.segments.empty() ? "media" : "unknown";
                std::fprintf(stderr, "[direct-hls] stage=playlist-parse depth=%u bytes=%zu playlist=%s segments=%zu reason=%s tag=%s\n",
                             level, manifest.data.size(), type, playlist.segments.size(), direct_error_name(parsed),
                             playlist.diagnostic_tag.empty() ? "none" : playlist.diagnostic_tag.c_str());
                if (parsed != DirectError::None) { download_error_ = parsed; return; }
                if (playlist.variants.empty()) {
                    if(std::find(attempted_media.begin(),attempted_media.end(),manifest.url)!=attempted_media.end()) {
                        fprintf(stderr,"[direct-hls] stage=variant-alias generation=%llu attempt=%zu result=already-probed\n",
                                (unsigned long long)play.generation,attempt+1);
                        if(retry_variant(last_variant_error,"same-media")) break;
                        download_error_=last_variant_error;
                        return;
                    }
                    attempted_media.push_back(manifest.url);
                    break;
                }
                if (level == 1 || attempt) { download_error_ = DirectError::PlaylistNested; return; }
                split_audio=std::move(playlist.separate_audio);
                variants=std::move(playlist.variants);
                play.uri=variants.front();
            }
            if(try_alternate) continue;
            const auto external=split_audio.find(play.uri);
            const bool split=external!=split_audio.end();
            DirectPlaylist audio_playlist;
            bool split_mp4=false;
            if(split) {
                const auto audio_manifest=network_.fetch(external->second,
                    direct_playlist_limit(external->second,play.encrypted),true,{},"split-audio");
                if(cancelled_) return;
                if(audio_manifest.status!=200) {
                    download_error_=fetch_error(audio_manifest);
                    fprintf(stderr,"[split-audio] stage=manifest-fetch status=%d\n",audio_manifest.status);
                    return;
                }
                const auto audio_result=direct_parse_playlist(audio_manifest.data,audio_manifest.url,audio_playlist,play.encrypted);
                fprintf(stderr,"[split-audio] stage=playlist-parse reason=%s segments=%zu maps=%zu duration-ms=%lld first-ms=%lld\n",
                        direct_error_name(audio_result),audio_playlist.segments.size(),audio_playlist.maps.size(),
                        (long long)(audio_playlist.duration_ns/1000000),
                        (long long)(audio_playlist.segments.empty()?0:audio_playlist.segments.front().duration_ns/1000000));
                fprintf(stderr,"[split-video] segments=%zu maps=%zu duration-ms=%lld first-ms=%lld\n",
                        playlist.segments.size(),playlist.maps.size(),(long long)(playlist.duration_ns/1000000),
                        (long long)(playlist.segments.empty()?0:playlist.segments.front().duration_ns/1000000));
                // No key fetching or encrypted-media fallback. Abort on any
                // invalid, encrypted or nested external audio playlist.
                if(audio_result!=DirectError::None || !audio_playlist.variants.empty() || audio_playlist.segments.empty()) {
                    download_error_=audio_result==DirectError::None?DirectError::SeparateAudio:audio_result;
                    return;
                }
                split_mp4=audio_playlist.maps.size()==1 && playlist.maps.size()==1;
                const bool split_ts=audio_playlist.maps.empty() && playlist.maps.empty();
                bool aligned=audio_playlist.segments.size()==playlist.segments.size() && (split_mp4||split_ts);
                if(aligned) for(size_t i=0;i<playlist.segments.size();++i) {
                    const auto& v=playlist.segments[i]; const auto& a=audio_playlist.segments[i];
                    if(v.period||a.period||
                       (split_mp4?(v.init!=1||a.init!=1):(v.init||a.init||v.range.length||a.range.length))||
                       std::abs(v.start_ns-a.start_ns)>20000000 || std::abs(v.duration_ns-a.duration_ns)>20000000) {
                        fprintf(stderr,"[split-fmp4] stage=alignment index=%zu v-init=%u a-init=%u v-period=%u a-period=%u delta-start-ns=%lld delta-duration-ns=%lld\n",
                            i,v.init,a.init,v.period,a.period,(long long)(v.start_ns-a.start_ns),(long long)(v.duration_ns-a.duration_ns));
                        aligned=false;break;
                    }
                }
                if(!aligned) {
                    fprintf(stderr,"[split-audio] stage=alignment reason=unsupported-layout\n");
                    download_error_=DirectError::SeparateAudio;return;
                }
                fprintf(stderr,"[split-audio] stage=probe-complete mode=%s\n",split_mp4?"paired-fmp4":"paired-ts");
            }
            fprintf(stderr,"[direct-session] stage=playlist-ready generation=%llu segments=%zu\n",
                    (unsigned long long)play.generation,playlist.segments.size());
            double requested=play.position_seconds?play.position*second:play.position*playlist.duration_ns;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if(initial_seek_set_) requested=initial_seek_position_*second;
                initial_target_selected_=true;
            }
            duration_ns_=playlist.duration_ns;
            const int64_t target = int64_t(std::max(0.0, std::min(requested, double(playlist.duration_ns - 1))));
            auto segment = std::upper_bound(playlist.segments.begin(), playlist.segments.end(), target,
                [](int64_t time, const DirectSegment& item) { return time < item.start_ns; });
            --segment;
            AudioDecoder aac;
            HlsAudioDecoder audio;
            bool mute=false;
            int64_t split_last_pts=INT64_MIN,split_last_end=INT64_MIN;
            int64_t origin = 0, previous_dts = 0, previous_pts = 0, previous_audio_pts = 0;
            int64_t previous_decode_end = 0, previous_mp4_end = 0, previous_mp4_offset = 0;
            DirectAccessUnit previous_video;
            int video_codec=-1;
            unsigned prepared = 0;
            int width = 0, height = 0, audio_rate = 0, audio_channels = 0, audio_codec=-1;
            unsigned loaded_map=0, loaded_period=0;
            std::string init, split_audio_init;
            for (; segment != playlist.segments.end(); ++segment) {
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    // A timed wait uses the pthread ABI supported by the B7 toolchain.
                    while (!cancelled_ && pending_) slot_.wait_for(lock, std::chrono::milliseconds(250));
                    if (cancelled_) return;
                }

                bool boundary=prepared&&segment->period!=loaded_period;
                if (segment->init!=loaded_map) {
                    download_stage_=DirectStage::InitSegment;
                    const auto& map=playlist.maps[segment->init-1];
                    auto response=network_.fetch(map.url,1024*1024,false,map.range,"init");
                    if(cancelled_) return;
                    download_http_=response.http_status;
                    const auto error=response.status!=200
                        ? (fetch_error(response)==DirectError::FetchFailed?DirectError::InitFetch:fetch_error(response))
                        : response.data.empty()?DirectError::PlaylistInitSegment:DirectError::None;
                    if(prepared<3||error!=DirectError::None)
                        fprintf(stderr,"[direct-hls] stage=init-segment generation=%llu map=%u bytes=%zu range=%d reason=%s\n",
                                (unsigned long long)play.generation,segment->init,response.data.size(),
                                int(map.range.length!=0),direct_error_name(error));
                    if(error!=DirectError::None){
                        if(!prepared && retry_missing(response,error)) break;
                        download_error_=error; return;
                    }
                    boundary|=prepared&&init!=response.data;
                    init.swap(response.data);
                    loaded_map=segment->init;
                    if(!prepared && direct_mp4_init_is_av1(init)) {
                        download_codec_="av1";
                        download_container_="fmp4";
                        fprintf(stderr,"[direct-hls] stage=variant-init generation=%llu attempt=%zu codec=av1 "
                                "reason=unsupported-video-codec\n",(unsigned long long)play.generation,attempt+1);
                        if(retry_variant(DirectError::VideoCodec,"av1")) break;
                        download_error_=DirectError::VideoCodec;
                        return;
                    }
                }
                loaded_period=segment->period;
                if (boundary) {
                    aac.reset();
                    audio.reset();
                    width=height=audio_rate=audio_channels=0;
                }
                download_stage_ = DirectStage::SegmentFetch;
                auto response = network_.fetch(segment->url, 8 * 1024 * 1024,false,segment->range);
                if((split_mp4 || (play.encrypted && !prepared && !split && response.http_status==0)) &&
                   !cancelled_ && !response.cancelled &&
                   response.status==504 && !response.limit_exceeded && !response.range_rejected &&
                   (response.http_status==0 || response.http_status==200 || response.http_status==206)) {
                    fprintf(stderr,"[split-fmp4] stage=video-fetch-retry index=%zu reason=timeout attempt=2\n",
                            size_t(segment-playlist.segments.begin()));
                    response=network_.fetch(segment->url,8*1024*1024,false,segment->range);
                }
                if (cancelled_) return;
                download_http_=response.http_status;
                if (response.status != 200) {
                    const auto error=fetch_error(response);
                    if(!prepared && retry_missing(response,error)) break;
                    if(!prepared && play.encrypted && !split && attempt<2 &&
                       error==DirectError::FetchTimeout && !response.http_status &&
                       retry_variant(error,"segment-timeout")) break;
                    download_error_=error; return;
                }
                download_stage_ = DirectStage::SegmentDemux;
                std::unique_ptr<Job> job(new Job);
                const auto next=segment+1;
                const bool final_segment=next==playlist.segments.end();
                const bool drain=final_segment || next->period!=segment->period;
                const bool continuing_init=segment!=playlist.segments.begin() &&
                    (segment-1)->period==segment->period && (segment-1)->init==segment->init;
                auto result=direct_demux_segment(response.data,init,cancelled_,aac,audio,width,height,
                                                 mute||split,drain,continuing_init,job->segment);
                if (cancelled_) return;
                if(split && !split_mp4 && result==DirectError::VideoTimestamp &&
                   !strcmp(job->segment.timestamp_problem,"missing-pts") && !cancelled_) {
                    result=direct_demux_segment(response.data,init,cancelled_,aac,audio,width,height,
                                                true,drain,continuing_init,job->segment,false,0,true);
                    if(prepared<2) fprintf(stderr,"[cinebeam-ts] PES retry result=%s packets=%u problem=%s\n",
                        direct_error_name(result),job->segment.video_packets,job->segment.timestamp_problem);
                }
                if(split && !mute && result==DirectError::None) {
                    const size_t index=size_t(segment-playlist.segments.begin());
                    const auto& a=audio_playlist.segments[index];
                    if(split_mp4 && split_audio_init.empty()) {
                        download_stage_=DirectStage::InitSegment;
                        const auto& map=audio_playlist.maps[a.init-1];
                        auto audio_init_response=network_.fetch(map.url,1024*1024,false,map.range,"split-audio-init");
                        if(cancelled_) return;
                        download_http_=audio_init_response.http_status;
                        if(audio_init_response.status!=200 || audio_init_response.data.empty()) {
                            download_error_=audio_init_response.status!=200?fetch_error(audio_init_response):DirectError::PlaylistInitSegment;
                            return;
                        }
                        split_audio_init.swap(audio_init_response.data);
                        fprintf(stderr,"[split-fmp4] stage=audio-init bytes=%zu range=%d\n",split_audio_init.size(),int(map.range.length!=0));
                    }
                    download_stage_=DirectStage::SegmentFetch;
                    auto audio_response=network_.fetch(a.url,8*1024*1024,false,a.range,"split-audio-segment");
                    // A completed HTTP response is not a completed transfer.
                    // Retry a transient timeout once, never use partial data.
                    if(split_mp4 && !cancelled_ && !audio_response.cancelled &&
                       audio_response.status==504 && !audio_response.limit_exceeded &&
                       !audio_response.range_rejected &&
                       (audio_response.http_status==0 || audio_response.http_status==200 ||
                        audio_response.http_status==206)) {
                        fprintf(stderr,"[split-fmp4] stage=audio-fetch-retry index=%zu reason=timeout attempt=2\n",index);
                        audio_response=network_.fetch(a.url,8*1024*1024,false,a.range,"split-audio-segment");
                    }
                    if(cancelled_) return;
                    if(audio_response.status!=200) {
                        download_http_=audio_response.http_status;
                        download_error_=fetch_error(audio_response);return;
                    }
                    download_stage_=DirectStage::SegmentDemux;
                    DirectDemuxedSegment pcm;
                    int64_t anchor=job->segment.first_video_pts_ns;
                    for(const auto& packet:job->segment.packets)
                        if(packet.video) anchor=std::min(anchor,packet.pts_ns);
                    const bool audio_continuing=split_mp4 && index>0;
                    const auto audio_result=direct_demux_segment(audio_response.data,split_audio_init,cancelled_,
                        aac,audio,0,0,false,drain,audio_continuing,pcm,true,anchor);
                    if(cancelled_) return;
                    if(audio_result!=DirectError::None || pcm.packets.empty()) {
                        fprintf(stderr,"[split-audio] stage=segment-demux index=%zu reason=%s container=%s bytes=%zu codec=%s\n",
                            index,direct_error_name(audio_result),pcm.container,audio_response.data.size(),pcm.audio_codec_name);
                        // Only before the decoder starts, recover from unsupported
                        // clear audio. Never ignore encryption or fetch errors.
                        if(!prepared && (audio_result==DirectError::SegmentContainer || audio_result==DirectError::AudioCodec)) {
                            mute=true;aac.reset();audio.reset();
                            fprintf(stderr,"[split-audio] stage=fallback mode=video-only reason=%s\n",direct_error_name(audio_result));
                        } else {
                            download_error_=audio_result==DirectError::None?DirectError::AudioCodec:audio_result;return;
                        }
                    }
                    if(!mute) {
                    auto& v=job->segment;
                    const auto skew=pcm.packets.front().pts_ns-v.first_video_pts_ns;
                    const auto end_skew=pcm.packets.back().pts_ns+pcm.packets.back().duration_ns-v.video_decode_end_ns;
                    if(prepared<3 || std::abs(skew)>500000000 || std::abs(end_skew)>500000000)
                        fprintf(stderr,"[split-audio] stage=pair index=%zu codec=%s packets=%u first-skew-ns=%lld end-skew-ns=%lld\n",
                            index,pcm.audio_codec_name,pcm.audio_packets,(long long)skew,(long long)end_skew);
                    if(std::abs(skew)>500000000 || std::abs(end_skew)>500000000) {
                        download_error_=DirectError::AudioTimestamp;return;
                    }
                    if(v.bytes>8*1024*1024 || pcm.bytes>8*1024*1024-v.bytes) {
                        download_error_=DirectError::StreamLimit;return;
                    }
                    v.audio_codec=pcm.audio_codec;v.audio_codec_name=pcm.audio_codec_name;
                    v.aac_sample_rate=pcm.aac_sample_rate;v.aac_channels=pcm.aac_channels;
                    v.audio_input_packets=pcm.audio_input_packets;v.audio_decoded_packets=pcm.audio_decoded_packets;
                    v.audio_frames=pcm.audio_frames;v.aac_without_pcm=pcm.aac_without_pcm;v.audio_fallback=nullptr;
                    for(auto& packet:pcm.packets) {
                        if(packet.pts_ns<=split_last_pts) {
                            if(split_last_pts-packet.pts_ns>100000000) {download_error_=DirectError::AudioTimestamp;return;}
                            continue;
                        }
                        if(split_last_end!=INT64_MIN && std::abs(packet.pts_ns-split_last_end)>250000000) {
                            fprintf(stderr,"[split-audio] stage=timeline reason=pcm-gap gap-ns=%lld\n",(long long)(packet.pts_ns-split_last_end));
                            download_error_=DirectError::AudioTimestamp;return;
                        }
                        split_last_pts=packet.pts_ns;split_last_end=packet.pts_ns+packet.duration_ns;
                        if(!v.audio_packets++) v.first_pcm_bytes=packet.data.size();
                        v.bytes+=packet.data.size();v.packets.push_back(std::move(packet));
                    }
                    if(!v.audio_packets) {download_error_=DirectError::AudioTimestamp;return;}
                    std::stable_sort(v.packets.begin(),v.packets.end(),[](const DirectAccessUnit& a,const DirectAccessUnit& b){return a.dts_ns<b.dts_ns;});
                    if(prepared<3) fprintf(stderr,"[split-audio] stage=merged index=%zu packets=%u pcm-rate=44100\n",index,v.audio_packets);
                    }
                }
                const auto& detected=job->segment;
                const char* audio_failure=detected.audio_fallback;
                if(!audio_failure&&width&&audio_codec>=0 &&
                    (detected.audio_codec!=audio_codec||detected.aac_sample_rate!=audio_rate||detected.aac_channels!=audio_channels))
                    audio_failure="audio-track-change";
                const bool ends_without_audio=final_segment && segment->duration_ns<=250000000 && width &&
                    !detected.audio_packets && audio_failure &&
                    (!strcmp(audio_failure,"no-audio-pcm")||!strcmp(audio_failure,"no-audio-track"));
                if(!prepared && result==DirectError::None && audio_failure &&
                   (!strcmp(audio_failure,"unsupported-audio-codec")||!strcmp(audio_failure,"unsupported-audio-container")||
                    !strcmp(audio_failure,"invalid-audio-config")) && retry_variant(DirectError::AudioCodec,detected.audio_codec_name))
                    break;
                if(split && !mute && result==DirectError::None && audio_failure) {
                    download_error_=DirectError::AudioCodec;return;
                }
                if(result==DirectError::None && audio_failure && !mute && !ends_without_audio) {
                    mute=true;
                    const auto* source_codec=detected.audio_codec_name;
                    const int source_channels=detected.aac_channels, source_rate=detected.aac_sample_rate;
                    // The audio track is part of the Starfish Load contract.
                    // Retire an already started A/V decoder only at a usable
                    // video random-access point. Reuse the downloaded bytes.
                    if(width) {
                        boundary=true;
                        width=height=0;
                        result=direct_demux_segment(response.data,init,cancelled_,aac,audio,0,0,true,false,continuing_init,job->segment);
                    }
                    aac.reset();
                    audio.reset();
                    fprintf(stderr,"[direct-hls-audio] generation=%llu source-codec=%s source-channels=%d source-rate=%d "
                            "output-format=none conversion=unsupported fallback=%s reason=%s\n",
                            (unsigned long long)play.generation,source_codec,source_channels,source_rate,
                            result==DirectError::None?"video-only":"fatal",audio_failure);
                }
                if(cancelled_) return;
                auto& media = job->segment;
                job->audio_enabled=!mute;
                download_codec_=media.video_codec_name;
                download_container_=media.container;
                if (prepared < 3 || result != DirectError::None)
                    log_segment(media, result, size_t(segment - playlist.segments.begin()));
                if (result != DirectError::None) {
                    if (!prepared &&
                        (result==DirectError::VideoCodec || result==DirectError::H264Format || result==DirectError::HevcProfile ||
                         result==DirectError::HevcGeometry || result==DirectError::HevcFrameRate ||
                         result==DirectError::HevcHdr || result==DirectError::AudioCodec) &&
                        retry_variant(result,media.video_codec_name)) break;
                    download_error_ = result;
                    return;
                }
                if(!mute && (prepared==0||boundary)) {
                    fprintf(stderr,"[direct-hls-audio] generation=%llu source-codec=%s source-channels=%d source-rate=%d "
                            "output-format=s16le-stereo-44100 conversion=decode-pcm fallback=none "
                            "audio-demuxed=%u audio-decoded=%u frames-converted=%u\n",
                            (unsigned long long)play.generation,media.audio_codec_name,media.aac_channels,media.aac_sample_rate,
                            media.audio_input_packets,media.audio_decoded_packets,media.audio_frames);
                }
                if(!prepared)
                    fprintf(stderr,"[direct-hls] stage=variant-selected generation=%llu attempt=%zu codec=%s container=%s "
                            "geometry=%dx%d fps-milli=%d audio=%s\n",(unsigned long long)play.generation,attempt+1,
                            media.video_codec_name,media.container,media.width,media.height,media.input_fps_milli,
                            mute?"video-only":media.audio_codec_name);
                ++prepared;
                download_stage_ = DirectStage::SegmentTimeline;
                if (!width) {
                    origin = media.packets.front().dts_ns;
                    for (const auto& packet : media.packets) origin = std::min(origin, packet.pts_ns);
                    width = media.width;
                    height = media.height;
                    audio_rate = media.aac_sample_rate;
                    audio_channels = media.aac_channels;
                    audio_codec=media.audio_codec;
                    video_codec=media.video_codec;
                } else if(video_codec!=media.video_codec) {
                    download_error_=DirectError::TrackChange;
                    return;
                }
                const bool mp4=!init.empty();
                if(prepared>1 && !boundary) {
                    if(mp4 && media.hevc && media.mp4_dts_offset_ns==previous_mp4_offset &&
                       drop_repeated_hevc_sample(media,previous_video,previous_decode_end,previous_mp4_end))
                        fprintf(stderr,"[direct-timeline] generation=%llu segment=%zu action=drop-identical-video-sample dts-ns=%lld\n",
                                (unsigned long long)play.generation,size_t(segment-playlist.segments.begin()),
                                (long long)previous_dts);
                    // DTS advances in decode order. Compare end-exclusive
                    // sample intervals for fMP4 and leave PTS out of the gate.
                    const auto expected=mp4?previous_decode_end:previous_dts;
                    const auto gap=media.first_video_dts_ns-expected;
                    const auto source_gap=media.mp4_decode_start_ns-previous_mp4_end;
                    const char* reason=nullptr;
                    if(media.first_video_dts_ns<=previous_dts) reason="backward-dts";
                    else if(mp4 && source_gap < -media.video_tick_ns) reason="overlap";
                    else if(mp4 && media.mp4_dts_offset_ns!=previous_mp4_offset) reason="decode-origin-change";
                    else if(gap>250000000) reason="uncovered-gap";
                    if(reason || prepared<=3 || (mp4 && (gap!=0 || media.mp4_pts_offset_ns!=0) && prepared<=9))
                        fprintf(stderr,"[direct-timeline] generation=%llu segment=%zu track=%d timebase=%d/%d "
                            "reason=%s previous-pts-ns=%lld current-pts-ns=%lld previous-dts-ns=%lld current-dts-ns=%lld "
                            "expected-dts-ns=%lld gap-ns=%lld source-end-ns=%lld source-first-ns=%lld "
                            "edit-offset-ns=%lld pts-correction-ns=%lld\n",
                            (unsigned long long)play.generation,size_t(segment-playlist.segments.begin()),
                            media.video_track,media.video_timebase_num,media.video_timebase_den,reason?reason:"accepted",
                            (long long)previous_pts,(long long)media.first_video_pts_ns,(long long)previous_dts,
                            (long long)media.first_video_dts_ns,(long long)expected,(long long)gap,(long long)previous_mp4_end,
                            (long long)media.mp4_decode_start_ns,(long long)media.mp4_dts_offset_ns,
                            (long long)media.mp4_pts_offset_ns);
                    if(reason) {download_error_=DirectError::Discontinuity;return;}
                    if (mp4 && media.audio_packets) {
                        const auto first_audio=std::find_if(media.packets.begin(),media.packets.end(),[](const DirectAccessUnit& packet){return !packet.video;});
                        const auto audio_gap=first_audio->pts_ns-previous_audio_pts;
                        if(audio_gap<=0||audio_gap>250000000) {
                            fprintf(stderr,"[direct-timeline] generation=%llu segment=%zu track=audio reason=pcm-boundary "
                                "previous-pts-ns=%lld current-pts-ns=%lld gap-ns=%lld\n",
                                (unsigned long long)play.generation,size_t(segment-playlist.segments.begin()),
                                (long long)previous_audio_pts,(long long)first_audio->pts_ns,(long long)audio_gap);
                            download_error_=DirectError::AudioTimestamp;
                            return;
                        }
                    }
                }
                if (!init.empty() && media.audio_packets) {
                    const auto last_audio=std::find_if(media.packets.rbegin(),media.packets.rend(),[](const DirectAccessUnit& packet){return !packet.video;});
                    previous_audio_pts=last_audio->pts_ns;
                }
                previous_dts=media.last_video_dts_ns;
                previous_pts=media.last_video_pts_ns;
                previous_decode_end=media.video_decode_end_ns;
                previous_mp4_end=media.mp4_decode_end_ns;
                previous_mp4_offset=media.mp4_dts_offset_ns;
                if(mp4 && media.hevc)
                    previous_video=*std::find_if(media.packets.rbegin(),media.packets.rend(),
                                                  [](const DirectAccessUnit& item){return item.video;});
                job->position_ns = segment->start_ns + std::min(media.skipped_ns, segment->duration_ns);
                job->interval_start_ns = segment->start_ns;
                job->interval_end_ns = segment->start_ns + segment->duration_ns;
                job->decoder_origin_ns = origin;
                job->decoder_boundary=boundary;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    video_demuxed_ += media.video_packets;
                    audio_demuxed_ += media.audio_packets;
                    pending_ = std::move(job);
                    ++segments_prepared_;
                }
            }
            if(try_alternate) continue;
            finished_ = true;
            return;
        }
    } catch (const std::bad_alloc&) {
        download_error_ = DirectError::StreamLimit;
    } catch (const std::exception&) {
        download_error_ = DirectError::DownloadWorker;
    }
}

bool DirectBufferstream::take_next() {
    std::lock_guard<std::mutex> lock(mutex_);
    current_ = std::move(pending_);
    for (auto& track : tracks_) track.index = 0;
    slot_.notify_one();
    return bool(current_);
}

bool DirectBufferstream::fail(DirectError error) {
    status_.state = DirectState::Error;
    status_.error = error;
    std::fprintf(stderr, "[direct-bufferstream] stage=%s error=%s accepted-video=%llu accepted-audio=%llu\n",
        direct_stage_name(status_.stage), direct_error_name(error),
        static_cast<unsigned long long>(opened_ ? media_.feed_video_accepted.load() : 0),
        static_cast<unsigned long long>(opened_ ? media_.feed_audio_accepted.load() : 0));
    if (opened_ && !presented_) {
        std::fprintf(stderr, "[direct-player] stage=startup-failure owner=ui ready=%d play-attempts=%u play-accepted=%d playing=%d frames=%u preroll-bytes=%zu\n",
            int(media_.ready.load()), media_.play_attempts(), int(media_.play_accepted()), int(media_.playing.load()),
            media_.frames.load(), preroll_bytes_);
        for (unsigned kind = 0; kind < tracks_.size(); ++kind) {
            const auto& track = tracks_[kind];
            std::fprintf(stderr, "[direct-player] stage=feed-summary kind=%s attempts=%u accepted=%u retries=%u rejected=%u bytes=%zu pts-min-ns=%lld pts-max-ns=%lld\n",
                kind == Video ? "video" : "audio", track.attempts, track.accepted, track.retries, track.rejected,
                track.bytes, (long long)track.min_pts, (long long)track.max_pts);
        }
    }
    return false;
}

DirectError DirectBufferstream::startup_error() const {
    if (!opened_) return DirectError::StartupFetchTimeout;
    if (!feeds_ready()) return DirectError::InitialFeedTimeout;
    if (!media_.ready) return DirectError::LoadTimeout;
    if (!media_.play_accepted()) return DirectError::PlayRejected;
    if (!media_.playing) return DirectError::PlayingTimeout;
    return DirectError::FirstFrameTimeout;
}

bool DirectBufferstream::feeds_ready() const {
    return tracks_[Video].accepted && (!audio_enabled_||tracks_[Audio].accepted);
}

int64_t DirectBufferstream::buffered_until() const {
    return audio_enabled_?std::min(tracks_[Video].buffered_until,tracks_[Audio].buffered_until):tracks_[Video].buffered_until;
}

void DirectBufferstream::start_running(int64_t now) {
    clock_at_ = now;
    running_since_ = now;
}

void DirectBufferstream::backend_pause(bool pause, DirectOrigin origin) {
#ifdef UXAIR_DIRECT_BUILD
    const bool accepted = media_.direct_set_paused(pause);
#else
    media_.pause(pause);
    const bool accepted = true;
#endif
    if (control_records_++ < 32 || !accepted)
        fprintf(stderr,"[direct-session] stage=backend-rate generation=%llu decoder=%llu initiator=%s requested-rate=%d accepted=%d\n",
                (unsigned long long)status_.generation,(unsigned long long)decoder_generation_,
                direct_origin_name(origin),int(!pause),int(accepted));
    if (!accepted) fail(DirectError::ControlRejected);
}

void DirectBufferstream::progress_log(const char* stage, const char* reason, int64_t now) {
    std::array<size_t, 2> queued{};
    size_t retained_bytes = current_ ? current_->segment.bytes : 0;
    std::array<int64_t, 2> next_dts{{-1, -1}};
    if (current_) {
        const auto& packets = current_->segment.packets;
        for (size_t i = 0; i < packets.size(); ++i) {
            const auto kind = packets[i].video ? Video : Audio;
            if (i >= tracks_[kind].index) {
                if (!queued[kind]) next_dts[kind] = packets[i].dts_ns - current_->decoder_origin_ns;
                ++queued[kind];
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_) {
            queued[Video] += pending_->segment.video_packets;
            queued[Audio] += pending_->segment.audio_packets;
            retained_bytes += pending_->segment.bytes;
        }
    }
    const auto frame = media_.last_frame_event_ns.load();
    const auto age_ms = [now](int64_t at) { return at ? (long long)std::max(int64_t(0),now-at)/1000000 : -1LL; };
    const auto& video = tracks_[Video];
    const auto& audio = tracks_[Audio];
#ifdef UXAIR_DIRECT_BUILD
    const bool backend_paused = media_.direct_backend_paused();
#else
    const bool backend_paused = false;
#endif
    const auto cover = [this](const FeedTrack& track) { return (long long)std::max(int64_t(0),track.buffered_until-clock_ns_)/1000000; };
    fprintf(stderr,"[direct-session] stage=%s reason=%s generation=%llu decoder=%llu desired-rate=%d pause=%s backend=%s "
            "frames=%u frame-age-ms=%lld feed-age-ms=%lld active-ms=%lld playhead-ms=%lld video-buffer-ms=%lld audio-buffer-ms=%lld "
            "segments-prepared=%u v-demuxed=%u a-demuxed=%u fetch=%s fetch-done=%d v-queue=%zu a-queue=%zu v-submitted=%u a-submitted=%u v-accepted=%u a-accepted=%u "
            "v-retries=%u a-retries=%u next-v-dts-ns=%lld next-a-dts-ns=%lld last-v-dts-ns=%lld last-v-pts-ns=%lld last-a-pts-ns=%lld "
            "audio-underruns=%u audio-enabled=%d av-feed-delta-ms=%lld retained-media-bytes=%zu\n",
            stage,reason,(unsigned long long)status_.generation,(unsigned long long)decoder_generation_,
            int(!paused_),direct_origin_name(paused_?pause_origin_:buffering_?DirectOrigin::Buffering:DirectOrigin::None),
            backend_paused?"paused":media_.playing?"playing":media_.ready?"ready":"starting",
            media_.frames.load(),age_ms(frame),age_ms(last_feed_at_),age_ms(running_since_),(long long)(clock_ns_/1000000),
            cover(video),cover(audio),segments_prepared_.load(),video_demuxed_.load(),audio_demuxed_.load(),
            direct_stage_name(download_stage_.load()),int(finished_.load()),
            queued[Video],queued[Audio],video.attempts,audio.attempts,video.accepted,audio.accepted,video.retries,audio.retries,
            (long long)next_dts[Video],(long long)next_dts[Audio],
            (long long)video.last_dts,(long long)video.last_pts,(long long)audio.last_pts,audio_underruns_,int(audio_enabled_),
            video.accepted&&audio.accepted?(long long)(video.last_pts-audio.last_pts)/1000000:-1LL,retained_bytes);
}

// Kinopoisk also serves muxed AVC/TS. On CineBeam it needs the same
// PCM headroom and fresh decoder after pause as the HEVC/fMP4 path.
static bool cinebeam_https_pcm(const std::string& uri, const char* codec,
                               const char* container, int width, int height) {
    return uri.compare(0,8,"https://")==0 && width>0 && width<=1920 &&
           height>0 && height<=1080 && codec && container &&
           ((!strcmp(codec,"hevc") && !strcmp(container,"fmp4")) ||
            (!strcmp(codec,"h264") && !strcmp(container,"mpegts")));
}

void DirectBufferstream::feed_packets(int64_t now) {
    const bool preroll = !presented_;
    if (preroll && now < preroll_at_) return;
    // More scheduling headroom for the CineBeam's split-HLS PCM path.
    // 550 ms of stereo S16LE/44.1 kHz is 97020 bytes, below the
    // requested Starfish audio source buffer of 131072 bytes.
    const bool cinebeam_hls = play_.encrypted && audio_enabled_ &&
            (direct_mlhls_uri(play_.uri) ||
             cinebeam_https_pcm(play_.uri,status_.codec,status_.container,
                                status_.width,status_.height));
    const int64_t lead = cinebeam_hls ? 550000000LL : feed_lead;
    // Feed the reference pictures as well as the pictures at the target.
    // The target is a native presentation gate, not a synthetic position.
    const int64_t extra = preroll ? exact_target_ns_ : 0;
    const int64_t limit = preroll ? extra + std::min(preroll_duration, now - preroll_at_ + lead) :
        clock_ns_ + (paused_ || buffering_ ? 0 : now - clock_at_) + lead;
    const auto& packets = current_->segment.packets;
    std::array<bool, 2> retry{};
    for (unsigned count = 0; count < 24; ++count) {
        // A full audio queue cannot prevent the decoder from receiving its IDR.
        // Each track still consumes its packets in decode order.
        unsigned next = tracks_.size();
        for (unsigned kind = 0; kind < tracks_.size(); ++kind) {
            auto& track = tracks_[kind];
            while (track.index < packets.size()) {
                const auto& item=packets[track.index];
                if (item.video != (kind == Video)) { ++track.index; continue; }
                if (kind==Audio && exact_target_ns_>0) {
                    const auto p=item.pts_ns-current_->decoder_origin_ns;
                    // PCM is S16LE stereo, 44100 frames/s. Skip only samples
                    // preceding the target, never a compressed video packet.
                    if (p<exact_target_ns_ &&
                        (exact_target_ns_-p)*44100 >= int64_t(item.data.size()/4)*second) {
                        ++track.index; continue;
                    }
                }
                break;
            }
            if (retry[kind] || track.index == packets.size()) continue;
            const auto& packet = packets[track.index];
            if (packet.dts_ns - current_->decoder_origin_ns > limit) continue;
            const auto packet_cap=preroll_packets[kind]+unsigned(extra*60/second);
            const auto byte_cap=preroll_bytes+(extra?8*1024*1024:0);
            if (preroll && (track.accepted >= packet_cap || preroll_bytes_>=byte_cap ||
                            packet.data.size() > byte_cap - preroll_bytes_))
                continue;
            if (preroll && kind == Video && !track.attempts) { next = kind; break; }
            if (next == tracks_.size() || packets[tracks_[next].index].dts_ns > packet.dts_ns) next = kind;
        }
        if (next == tracks_.size()) break;
        auto& track = tracks_[next];
        const auto& packet = packets[track.index];
        auto pts = packet.pts_ns - current_->decoder_origin_ns;
        auto dts = packet.dts_ns - current_->decoder_origin_ns;
        size_t trim=0;
        if (!packet.video && exact_target_ns_>pts && exact_target_ns_>0) {
            const auto frames=( (exact_target_ns_-pts)*44100 + second-1 )/second;
            trim=size_t(frames)*4;
            if (trim>=packet.data.size()) { ++track.index; continue; }
            const auto delta=frames*second/44100;
            pts+=delta; dts+=delta;
        }
        status_.stage = preroll ? DirectStage::Preroll : DirectStage::PacketFeed;
        const auto result = media_.feed(packet.data.data()+trim, packet.data.size()-trim, pts, packet.video);
        ++track.attempts;
        if (result == FeedResult::Retry) ++track.retries;
        if (result == FeedResult::Error) ++track.rejected;
        if (track.attempts == 1 || (result == FeedResult::Accepted && !track.accepted) ||
            (result == FeedResult::Error && preroll)) {
            size_t queued = 0;
            for (size_t i = 0; i < packets.size(); ++i)
                queued += i >= tracks_[packets[i].video ? Video : Audio].index;
            std::fprintf(stderr, "[direct-player] stage=%s owner=ui kind=%s result=%s attempts=%u accepted=%u rejected=%u retries=%u bytes=%zu queued=%zu pts-ns=%lld dts-ns=%lld ready=%d playing=%d\n",
                result == FeedResult::Accepted ? "first-feed-accepted" : "feed-attempt", packet.video ? "video" : "audio",
                result == FeedResult::Accepted ? "accepted" : result == FeedResult::Retry ? "backpressure" : "rejected",
                track.attempts, track.accepted + unsigned(result == FeedResult::Accepted), track.rejected, track.retries,
                packet.data.size(), queued, (long long)pts, (long long)dts,
                int(media_.ready.load()), int(media_.playing.load()));
        }
        if (result == FeedResult::Retry) {
            retry[next] = true;
            if (!preroll && now - std::max(running_since_,track.last_accepted) > feed_timeout) {
                progress_log("stall",packet.video?"video-backpressure":"audio-backpressure",now);
                fail(DirectError::ProgressTimeout); return;
            }
            continue;
        }
        if (result != FeedResult::Accepted) { fail(DirectError::BufferstreamFeed); return; }
        if (!track.accepted++) track.min_pts = track.max_pts = pts;
        track.min_pts = std::min(track.min_pts, pts);
        track.max_pts = std::max(track.max_pts, pts);
        track.bytes += packet.data.size();
        if (preroll) preroll_bytes_ += packet.data.size();
        track.buffered_until = std::max(track.buffered_until, std::max(pts, dts) +
            std::max<int64_t>(0,packet.duration_ns-int64_t(trim/4)*second/44100));
        track.last_pts = pts;
        track.last_dts = dts;
        track.last_accepted = last_feed_at_ = now;
        ++track.index;
    }
    for (unsigned kind = 0; kind < tracks_.size(); ++kind) {
        auto& track = tracks_[kind];
        while (track.index < packets.size() && packets[track.index].video != (kind == Video)) ++track.index;
    }
    if (tracks_[Video].index == packets.size() && tracks_[Audio].index == packets.size()) current_.reset();
}

void DirectBufferstream::set_paused(bool pause, DirectOrigin origin, int64_t now) {
    if (paused_ == pause) return;
    if (pause && presented_ && !buffering_) clock_ns_ += now - clock_at_;
    paused_ = pause;
    pause_origin_ = pause ? origin : DirectOrigin::None;
    if (control_records_++ < 32)
        fprintf(stderr,"[direct-session] stage=%s generation=%llu decoder=%llu initiator=%s requested-rate=%d buffered=%d\n",
                pause?"pause":"resume",(unsigned long long)status_.generation,(unsigned long long)decoder_generation_,
                direct_origin_name(origin),int(!pause),int(buffering_));
    if (opened_ && presented_ && !buffering_) {
        if (!pause) start_running(now);
        backend_pause(pause, origin);
    } else if (opened_ && !presented_) {
        if (!pause && startup_paused_) opened_at_ = now;
        if (media_.play_accepted()) backend_pause(pause, origin);
    }
}

bool DirectBufferstream::control(const DirectCommand& command, int64_t now) {
    if (command.generation && command.generation!=play_.generation) return false;
    if (command.kind == DirectCommandKind::Pause || command.kind == DirectCommandKind::Resume) {
        // On this firmware, the native Pause/Play cycle can leave PCM
        // output distorted even while Feed continues to accept packets.
        // Reuse the same-generation seek path, including the FCUP cache.
        // Do not call Play on the old, paused decoder before releasing it.
        if (command.kind == DirectCommandKind::Resume && paused_ && opened_ &&
            presented_ && !eos_ && status_.state != DirectState::Error &&
            play_.encrypted && audio_enabled_ &&
            (direct_mlhls_uri(play_.uri) ||
             cinebeam_https_pcm(play_.uri,status_.codec,status_.container,
                                status_.width,status_.height))) {
            const double target = seek_due_ ? seek_position_ : double(position_ns_ + clock_ns_) / second;
            fprintf(stderr,"[cinebeam-resume] stage=decoder-restart generation=%llu decoder=%llu target=%.3f lead-ms=550\n",
                    (unsigned long long)play_.generation,(unsigned long long)decoder_generation_,target);
            paused_ = false;  // seek() copies this into start_paused.
            pause_origin_ = DirectOrigin::None;
            return seek(target, now);
        }
        set_paused(command.kind == DirectCommandKind::Pause, command.origin, now);
        return true;
    }
    if (command.kind == DirectCommandKind::Seek) {
        const auto playhead=double(position_ns_+clock_ns_)/second;
        if (!seek_due_ && presented_ && play_.origin==DirectOrigin::SenderSeek &&
            std::abs(command.position-play_.position)<.001 && playhead<command.position+.25) {
            if(control_records_++<32)
                fprintf(stderr,"[direct-session] stage=seek generation=%llu decoder=%llu position=%.3f result=duplicate\n",
                        (unsigned long long)play_.generation,(unsigned long long)decoder_generation_,command.position);
            return true;
        }
        seek_position_ = command.position;
        if (!seek_deadline_) seek_deadline_ = now + startup_seek_max_wait;
        seek_due_ = std::min(now + startup_seek_quiet, seek_deadline_);
        return true;
    }
    return false;
}

bool DirectBufferstream::seek(double position, int64_t now) {
    DirectCommand restarted = play_;
    restarted.position = position;
    restarted.position_seconds = true;
    restarted.start_paused = paused_;
    restarted.origin = DirectOrigin::SenderSeek;
    return open(restarted, now, session_);
}

void DirectBufferstream::update_snapshot(int64_t now) {
    status_.backend_loaded=opened_&&media_.ready;
    status_.frame_observed=opened_&&media_.frames>0;
    status_.audio_fed=opened_&&media_.feed_audio_accepted>0;
    status_.audio_enabled=opened_&&audio_enabled_;
    status_.upstream_fetches = network_.requests;
    status_.downloaded_bytes = network_.bytes;
    status_.relay_failures = network_.failures;
    status_.duration = double(duration_ns_.load()) / second;
    if(status_.backend_loaded)
        status_.position=std::min(status_.duration,double(position_ns_+(presented_?clock_ns_:exact_target_ns_))/second);
    else {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto target=seek_due_?seek_position_:initial_seek_set_?initial_seek_position_:
            play_.position_seconds?play_.position:play_.position*status_.duration;
        status_.position=status_.duration>0?std::min(status_.duration,target):target;
    }
    status_.loaded_start=status_.position;
    status_.loaded_end=status_.backend_loaded?std::min(status_.duration,
        double(position_ns_+buffered_until())/second):0;
    status_.ready_to_play=status_.backend_loaded&&feeds_ready();
    status_.seekable=status_.ready_to_play&&status_.duration>0;
    status_.backend_running=presented_&&status_.state==DirectState::Playing&&media_.playing;
    status_.decoder_generation=decoder_generation_;
    const auto age=[now](int64_t at){return at?std::max(int64_t(0),now-at)/1000000:int64_t(-1);};
    status_.frame_age_ms=opened_?age(media_.last_frame_event_ns):-1;
    status_.feed_age_ms=age(last_feed_at_);
    status_.upstream_http=download_http_;
    if(!opened_) {status_.codec=download_codec_;status_.container=download_container_;}
    std::lock_guard<std::mutex> lock(mutex_);
    status_.buffer_bytes = pending_ ? pending_->segment.bytes : 0;
    if (current_) for (size_t i = 0; i < current_->segment.packets.size(); ++i) {
        const auto& packet = current_->segment.packets[i];
        if (i >= tracks_[packet.video ? Video : Audio].index) status_.buffer_bytes += packet.data.size();
    }
}

DirectSnapshot DirectBufferstream::tick(int64_t now) {
    if (status_.state == DirectState::Error) { update_snapshot(now); return status_; }
    if(seek_due_ && now<seek_due_ && !presented_) {update_snapshot(now);return status_;}
    if (seek_due_ && now>=seek_due_) {
        seek_due_ = seek_deadline_ = 0;
        if(presented_) {
            if(!seek(seek_position_,now)) {update_snapshot(now);return status_;}
        } else {
            bool pending_manifest=false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if(!initial_target_selected_) {
                    initial_seek_position_=seek_position_;
                    initial_seek_set_=pending_manifest=true;
                }
            }
            if (!current_) take_next();
            const double original = play_.position_seconds ? play_.position : play_.position * duration_ns_ / second;
            const double target = seek_position_ * second;
            const int64_t start = opened_ ? opened_interval_start_ns_ : current_ ? current_->interval_start_ns : 0;
            const int64_t end = opened_ ? opened_interval_end_ns_ : current_ ? current_->interval_end_ns : 0;
            const bool same_fragment = target >= start && target < end;
            const bool unchanged = pending_manifest || same_fragment || ((play_.position_seconds || !play_.position || duration_ns_ > 0) &&
                                                    std::abs(seek_position_ - original) < .001);
            if (control_records_++ < 32)
                fprintf(stderr, "[direct-session] stage=startup-seek generation=%llu decoder=%llu position-ms=%lld result=%s\n",
                        (unsigned long long)status_.generation, (unsigned long long)decoder_generation_,
                        (long long)(seek_position_*1000), pending_manifest?"retained-fetch":unchanged?"retained":"restarted");
            if (!unchanged && !seek(seek_position_, now)) { update_snapshot(now); return status_; }
        }
    }
    const auto download_error = download_error_.load();
    if (download_error != DirectError::None) {
        status_.stage = download_stage_.load();
        fail(download_error);
        update_snapshot(now);
        return status_;
    }

    // Take the last published batch even when the worker just reached EOF.
    const bool more_available = current_ || take_next();
    if (opened_ && current_ && current_->decoder_boundary && presented_ && !paused_) {
        const auto timeline_end=std::min(current_->position_ns-position_ns_,
            std::max(tracks_[Video].buffered_until,tracks_[Audio].buffered_until));
        if (clock_ns_+(buffering_?0:now-clock_at_)>=timeline_end) {
            media_.close();
#ifdef UXAIR_DIRECT_BUILD
            if (!media_.direct_released()) {
                fail(DirectError::CleanupFailed);
                update_snapshot(now);
                return status_;
            }
#endif
            ++decoder_generation_;
            opened_=presented_=buffering_=eos_=false;
            exact_target_ns_=0;
            tracks_={};
            preroll_bytes_=0;
            reported_frames_=1;
            clock_at_=clock_ns_=preroll_at_=last_feed_at_=running_since_=eos_at_=next_progress_ns_=0;
            opened_at_=now;
            status_.state=DirectState::Loading;
            fprintf(stderr,"[direct-session] stage=decoder-queued generation=%llu decoder=%llu reason=discontinuity\n",
                    (unsigned long long)status_.generation,(unsigned long long)decoder_generation_);
        }
    }
    // take_next() has already moved the first job into current_ and
    // notified the producer. Keep the existing single pending slot and
    // wait for its next complete segment before opening this PCM decoder.
    // At EOF (e.g. a seek into the final segment) one job is sufficient.
    // The existing startup timeout and download-error path remain active.
    const bool cinebeam_prefetch = !opened_ && more_available && current_ &&
        play_.encrypted && current_->audio_enabled &&
        cinebeam_https_pcm(play_.uri,current_->segment.video_codec_name,current_->segment.container,
                           current_->segment.width,current_->segment.height);
    const bool prefetch_wait = cinebeam_prefetch &&
        segments_prepared_.load()<2 && !finished_.load();
    if (!opened_ && (!more_available || prefetch_wait)) status_.stage = download_stage_.load();
    if (!opened_ && more_available && !prefetch_wait) {
        if (cinebeam_prefetch)
            fprintf(stderr,"[cinebeam-prefetch] stage=start generation=%llu decoder=%llu prepared=%u eof=%d\n",
                    (unsigned long long)play_.generation,(unsigned long long)decoder_generation_,
                    segments_prepared_.load(),int(finished_.load()));
        status_.stage = DirectStage::BufferstreamLoad;
        status_.width = current_->segment.width;
        status_.height = current_->segment.height;
        position_ns_ = current_->position_ns;
        exact_target_ns_=0;
        // Only authenticated, unpaused seek/restart on the tested PCM paths.
        const char* exact_env=std::getenv("UXAIR_CINEBEAM_EXACT_RESUME");
        if (!exact_fallback_ && (!exact_env || strcmp(exact_env,"0")) && play_.encrypted &&
            play_.origin==DirectOrigin::SenderSeek && play_.position_seconds &&
            !paused_ && current_->audio_enabled &&
            (direct_mlhls_uri(play_.uri) ||
             cinebeam_https_pcm(play_.uri,current_->segment.video_codec_name,current_->segment.container,
                                current_->segment.width,current_->segment.height))) {
            const int64_t requested=int64_t(play_.position*second);
            const int64_t offset=requested-position_ns_;
            if (offset>0 && offset<=8*second && requested<current_->interval_end_ns &&
                current_->segment.starts_with_idr)
                exact_target_ns_=offset;
        }
#ifdef UXAIR_DIRECT_BUILD
        media_.direct_decode_target(exact_target_ns_);
#endif
        if (exact_target_ns_)
            fprintf(stderr,"[cinebeam-exact] stage=load base-ns=%lld target-ns=%lld offset-ns=%lld\n",
                    (long long)position_ns_,(long long)(position_ns_+exact_target_ns_),
                    (long long)exact_target_ns_);
        opened_interval_start_ns_ = current_->interval_start_ns;
        opened_interval_end_ns_ = current_->interval_end_ns;
#ifdef UXAIR_DIRECT_BUILD
        media_.guard_direct_callbacks(direct_native_json_summary);
#endif
        const auto& media = current_->segment;
        audio_enabled_=current_->audio_enabled;
        status_.codec=media.video_codec_name;
        status_.container=media.container;
        current_->decoder_boundary=false;
        const bool uhd = media.hevc && direct_hevc_uhd(media.width,media.height);
        const int fps = !uhd && media.input_fps_milli>40000 ? 60 : 30;
        std::fprintf(stderr, "[direct-player] stage=create owner=ui generation=%llu decoder=%llu video=%s "
                     "geometry=%dx%d input-fps-milli=%d max-fps=%d audio=%s\n",
                     (unsigned long long)status_.generation,(unsigned long long)decoder_generation_,media.hevc?"H265":"H264",
                     media.width,media.height,media.input_fps_milli,fps,audio_enabled_?"s16le-stereo-44100":"disabled");
        opened_ = media_.open(UXAIR_APP_ID,status_.width,status_.height,audio_enabled_,44100,
                              2 * 1024 * 1024,1920,1080,media.hevc?MirrorCodec::ExperimentalHevc:MirrorCodec::H264,fps);
        std::fprintf(stderr,"[direct-player] stage=bufferstream-load generation=%llu decoder=%llu accepted=%d\n",
                     (unsigned long long)status_.generation,(unsigned long long)decoder_generation_,int(opened_));
        if (!opened_) fail(DirectError::BufferstreamStart);
        // The next tick's time is after the synchronous Load() call.
        update_snapshot(now);
        return status_;
    }
    if (opened_) {
        if (!preroll_at_) {
            preroll_at_ = now + preroll_delay;
            std::fprintf(stderr, "[direct-player] stage=feed-ready owner=ui gate=load-return delay-ms=200 ready=%d playing=%d\n",
                         int(media_.ready.load()), int(media_.playing.load()));
        }
#ifdef UXAIR_DIRECT_BUILD
        media_.direct_hold_start(paused_ && !presented_);
#endif
        media_.tick();
    }
    if (opened_ && media_.failed) fail(DirectError::NativeError);
    if (status_.state == DirectState::Error) { update_snapshot(now); return status_; }

    if (buffering_ && more_available) {
        buffering_ = false;
        if (!paused_) {
            start_running(now);
            backend_pause(false,DirectOrigin::Buffering);
        }
    }
    if (status_.state == DirectState::Error) { update_snapshot(now); return status_; }
    if (opened_ && more_available && !current_->decoder_boundary && (!paused_ || !presented_)) feed_packets(now);
    if (status_.state == DirectState::Error) { update_snapshot(now); return status_; }

    bool exact_ready=true;
#ifdef UXAIR_DIRECT_BUILD
    if (exact_target_ns_ && !presented_) {
        const auto actual=media_.direct_frame_pts();
        exact_ready=actual>=exact_target_ns_ && actual<=exact_target_ns_+second;
        if (exact_ready && media_.ready && media_.playing && media_.frames && feeds_ready()) {
            clock_ns_=actual;
            fprintf(stderr,"[cinebeam-exact] stage=target-observed requested-ns=%lld observed-ns=%lld delta-ns=%lld\n",
                    (long long)exact_target_ns_,(long long)actual,(long long)(actual-exact_target_ns_));
        }
    }
#endif
    if (opened_ && media_.ready && media_.playing && !presented_ && media_.frames && feeds_ready() && exact_ready) {
        presented_ = true;
        start_running(now);
        if (paused_) backend_pause(true,pause_origin_);
        std::fprintf(stderr, "[direct-bufferstream] decoder-progress geometry=%ux%u video=%s audio=%s\n",
                     status_.width,status_.height,status_.codec,audio_enabled_?"pcm":"disabled");
        if (play_.replacement && !replacement_reported_) {
            replacement_reported_ = true;
            fprintf(stderr,"[direct-session] stage=replace-completed generation=%llu decoder=%llu elapsed-ms=%lld rate=%d\n",
                    (unsigned long long)status_.generation,(unsigned long long)decoder_generation_,
                    (long long)std::max(int64_t(0),now/1000000-play_.admitted_ms),int(!paused_));
        }
    }
    startup_paused_ = paused_ && opened_ && !presented_ && media_.ready && feeds_ready();
    if (!presented_ && !startup_paused_ && now - opened_at_ > startup_timeout) {
        if (exact_target_ns_ && !exact_fallback_) {
            // Fail back once to the proven segment-boundary restart for
            // this session if the legacy firmware does not honor the gate.
            exact_fallback_=true;
            const double target=play_.position;
            fprintf(stderr,"[cinebeam-exact] stage=fallback reason=target-timeout target=%.3f\n",target);
            seek(target,now);
            update_snapshot(now);
            return status_;
        }
        const auto reason = startup_error();
        if (reason == DirectError::InitialFeedTimeout) status_.stage = DirectStage::Preroll;
        else if (reason == DirectError::LoadTimeout) status_.stage = DirectStage::AwaitLoad;
        else if (reason == DirectError::PlayRejected) status_.stage = DirectStage::Play;
        else if (reason == DirectError::PlayingTimeout) status_.stage = DirectStage::AwaitPlaying;
        else if (reason == DirectError::FirstFrameTimeout) status_.stage = DirectStage::AwaitFirstFrame;
        fail(reason);
        update_snapshot(now);
        return status_;
    }

    if (presented_ && !paused_ && !buffering_) {
        clock_ns_ += now - clock_at_;
        clock_at_ = now;
    }

    if (presented_ && !current_) {
        if (finished_) {
            if (!take_next() && !eos_) {
                eos_ = true;
                eos_at_ = now;
                media_.eos();
            }
        } else if (!paused_ && !buffering_ && clock_ns_ >= buffered_until()) {
            buffering_ = true;
            if (audio_enabled_ && clock_ns_ >= tracks_[Audio].buffered_until) ++audio_underruns_;
            backend_pause(true,DirectOrigin::Buffering);
            if (control_records_ < 32) progress_log("buffering","waiting-for-segment",now);
        }
    }
    if (status_.state != DirectState::Error && presented_ && !paused_ && !buffering_ && !eos_) {
        const auto frame = media_.last_frame_event_ns.load();
        const auto frames = media_.frames.load();
        if (now - std::max(running_since_, frame) > frame_timeout) {
            const char* reason = current_?"no-decoder-frames":"no-decoder-frames-while-draining";
#ifdef UXAIR_DIRECT_BUILD
            if (media_.direct_backend_paused()) reason="backend-paused";
#endif
            progress_log("stall",reason,now);
            fail(DirectError::ProgressTimeout);
        } else if (progress_records_ < 7 && frames > reported_frames_ && clock_ns_ >= next_progress_ns_ + second) {
            progress_log("continuous-playback","decoder-callbacks",now);
            reported_frames_ = frames;
            ++progress_records_;
            next_progress_ns_ = clock_ns_ + 9 * second;
        }
    }
    if (status_.state != DirectState::Error) {
        if (eos_ && media_.ended) {
            status_.state = DirectState::Ended;
            clock_ns_ = std::max<int64_t>(0, duration_ns_ - position_ns_);
        } else if (eos_ && !paused_ && now - std::max(eos_at_,running_since_) > feed_timeout) {
            progress_log("stall","await-eos",now);
            fail(DirectError::ProgressTimeout);
        } else if (paused_ && (presented_ || startup_paused_)) {
            status_.state = DirectState::Paused;
        } else if (buffering_) {
            status_.state = DirectState::Buffering;
        } else {
            status_.state = presented_ ? DirectState::Playing : DirectState::Loading;
        }
    }
    update_snapshot(now);
    return status_;
}

bool DirectBufferstream::close(bool preserve_fcup) {
    cancelled_ = true;
    network_.cancel();
    if (session_) session_->cancel_fetch();
    slot_.notify_all();
    if (worker_.joinable()) worker_.join();
    if(!preserve_fcup) fcup_manifests_.clear();
    network_.sender_manifest = {};
    network_.stop();
    session_ = nullptr;
    pending_.reset();
    current_.reset();
    media_.close();
    opened_ = presented_ = paused_ = buffering_ = eos_ = false;
    startup_paused_ = false;
    exact_target_ns_=0;
    tracks_ = {};
    preroll_bytes_ = 0;
    pause_origin_ = DirectOrigin::None;
    control_records_ = progress_records_ = audio_underruns_ = 0;
    reported_frames_ = 1;
    seek_due_ = seek_deadline_ = 0;
    preroll_at_ = clock_at_ = clock_ns_ = position_ns_ = last_feed_at_ = running_since_ = eos_at_ = next_progress_ns_ = 0;
#ifdef UXAIR_DIRECT_BUILD
    return media_.direct_released();
#else
    return true;
#endif
}
