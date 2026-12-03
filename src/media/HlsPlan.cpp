#include "media/HlsPlan.h"
#include <initializer_list>
#include <stdexcept>

namespace sv {
HlsPlan makeHlsPlan(const std::string& ffmpeg, const std::string& source, const std::string& stage,
                    int videoIndex, int audioIndex, int height) {
    if (height < 2 || videoIndex < 0) throw std::runtime_error("invalid plan input");
    HlsPlan plan;
    auto& heights = plan.heights;
    // The VM has two vCPUs. Keep two adaptive levels so a third encoder does
    // not make the single Worker appear stuck in PROCESSING.
    for (int h : {360,720}) if (h <= height) heights.push_back(h);
    if (heights.empty()) heights.push_back(height / 2 * 2);
    auto& args = plan.arguments;
    args = {ffmpeg,"-nostdin","-hide_banner","-loglevel","error","-nostats","-y",
        "-protocol_whitelist","file,pipe","-format_whitelist","mov,matroska,webm,avi,mpegts,flv,ogg",
        "-i",source,"-filter_complex_threads","2"};
    const auto count = heights.size();
    std::string filter = "[0:" + std::to_string(videoIndex) + "]split=" + std::to_string(count);
    for (std::size_t i = 0; i < count; ++i) filter += "[in" + std::to_string(i) + ']';
    for (std::size_t i = 0; i < count; ++i) {
        const auto n = std::to_string(i);
        filter += ";[in" + n + "]fps=30,scale=-2:" + std::to_string(heights[i]) + ",setsar=1[out" + n + ']';
    }
    args.insert(args.end(), {"-filter_complex",filter});
    for (std::size_t i = 0; i < count; ++i) {
        args.insert(args.end(), {"-map","[out" + std::to_string(i) + ']'});
        if (audioIndex >= 0) args.insert(args.end(), {"-map","0:" + std::to_string(audioIndex)});
    }
    args.insert(args.end(), {"-c:v","libx264","-preset","superfast","-pix_fmt","yuv420p","-threads:v","0",
        "-g","120","-keyint_min","120","-sc_threshold","0","-force_key_frames","expr:gte(t,n_forced*4)"});
    std::string mapping;
    for (std::size_t i = 0; i < count; ++i) {
        const auto n = std::to_string(i);
        const int rate = heights[i] <= 360 ? 800 : heights[i] <= 720 ? 2800 : 5000;
        args.insert(args.end(), {"-b:v:"+n,std::to_string(rate)+"k","-maxrate:v:"+n,std::to_string(rate)+"k",
            "-bufsize:v:"+n,std::to_string(rate*2)+"k"});
        if (i) mapping += ' ';
        mapping += "v:" + n;
        if (audioIndex >= 0) mapping += ",a:" + n;
        mapping += ",name:" + std::to_string(heights[i]) + 'p';
    }
    if (audioIndex >= 0) args.insert(args.end(), {"-c:a","aac","-b:a","128k","-ac","2","-ar","48000"});
    args.insert(args.end(), {"-max_muxing_queue_size","2048","-f","hls","-hls_time","4","-hls_playlist_type","vod",
        "-hls_flags","independent_segments","-hls_segment_type","fmp4","-var_stream_map",mapping,
        "-master_pl_name","master.m3u8","-hls_segment_filename",stage + "/%v/seg_%06d.m4s",
        stage + "/%v/index.m3u8"});
    return plan;
}
}
