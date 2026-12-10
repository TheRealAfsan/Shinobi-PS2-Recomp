// LOCAL PATCH (online co-op, 2026-11-29): the host's sound to the guest (online_coop_plan.md, "Host audio").
// The final 48 kHz stereo mix (SPU2 + CRI streams, as the sound card gets it) is tapped in the audio callback.
// (2026-11-29, later) Opus (FFmpeg's own encoder, 128 kbit/s, its lowest delay): AUDIO_OPUS packets, u32 index of the
// frame's first sample, then one Opus packet. Raw PCM was about 1.5 Mbit/s - as much as the lowest picture rate - on
// uploads that are often small. If Opus cannot be opened: raw 16-bit PCM as before, 240 frames (5 ms) a packet
// (AUDIO: u32 frame index, then 960 bytes). PS2X_NET_PCM=1 forces raw PCM (tests).
#include "ps2_netplay.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

bool ps2xNetHosting(); // ps2_netplay_game.cpp

namespace
{
    constexpr uint32_t kFramesPerPacket = 240;
    int16_t g_block[kFramesPerPacket * 2];
    uint32_t g_fill = 0;
    uint32_t g_frameIndex = 0;

    // Opus
    AVCodecContext *g_opus = nullptr;
    AVFrame *g_opusFrame = nullptr;
    AVPacket *g_opusPacket = nullptr;
    bool g_opusTried = false;
    int g_opusSize = 0;        // samples per Opus frame (from the encoder)
    int g_opusFill = 0;        // samples in g_opusFrame so far
    uint32_t g_opusIndex = 0;  // index of the first sample in the frame being filled

    bool openOpus()
    {
        g_opusTried = true;
        if (std::getenv("PS2X_NET_PCM"))
            return false;
        const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_OPUS);
        if (!codec)
            return false;
        AVCodecContext *c = avcodec_alloc_context3(codec);
        c->sample_rate = 48000;
        c->sample_fmt = AV_SAMPLE_FMT_FLTP;
        av_channel_layout_default(&c->ch_layout, 2);
        c->bit_rate = 128000;
        c->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL; // (FFmpeg's own Opus encoder is marked experimental)
        // 20 ms of look-ahead: 20 ms frames, 50 packets a second (10 gave 2.5 ms frames: 400 small packets a second, the
        // packet overhead eating much of what Opus saves)
        av_opt_set_double(c->priv_data, "opus_delay", 20.0, 0);
        if (avcodec_open2(c, codec, nullptr) < 0 || c->frame_size <= 0)
        {
            avcodec_free_context(&c);
            std::fprintf(stderr, "[net] Opus could not be opened: sound goes as raw PCM\n");
            return false;
        }
        g_opus = c;
        g_opusSize = c->frame_size;
        g_opusFrame = av_frame_alloc();
        g_opusFrame->format = c->sample_fmt;
        g_opusFrame->sample_rate = 48000;
        g_opusFrame->nb_samples = g_opusSize;
        av_channel_layout_copy(&g_opusFrame->ch_layout, &c->ch_layout);
        av_frame_get_buffer(g_opusFrame, 0);
        g_opusPacket = av_packet_alloc();
        std::fprintf(stderr, "[net] sound: Opus %d kbit/s, %d samples a frame (%.1f ms), encoder delay %d samples\n",
                     static_cast<int>(c->bit_rate / 1000), g_opusSize, g_opusSize / 48.0, c->initial_padding);
        return true;
    }

    void sendOpusPackets()
    {
        while (avcodec_receive_packet(g_opus, g_opusPacket) == 0)
        {
            if (g_opusPacket->size > 0 && g_opusPacket->size <= 1300)
            {
                uint8_t packet[4 + 1300];
                // the index of the packet's first sample (pts, in samples), as the guest's timeline wants
                const uint32_t index = static_cast<uint32_t>(g_opusPacket->pts);
                std::memcpy(packet, &index, 4);
                std::memcpy(packet + 4, g_opusPacket->data, static_cast<size_t>(g_opusPacket->size));
                // (2026-11-29, online soak at 2% loss: 9 sound underruns in 5 minutes, each lost packet a 20 ms hole) every
                // Opus packet is sent twice: ~128 kbit/s more, and the guest drops the copy it already has (by index)
                ps2x::net::sendPacket(ps2x::net::kAudioOpus, packet, 4u + static_cast<size_t>(g_opusPacket->size));
                ps2x::net::sendPacket(ps2x::net::kAudioOpus, packet, 4u + static_cast<size_t>(g_opusPacket->size));
            }
            av_packet_unref(g_opusPacket);
        }
    }
}

// From the audio thread, after the mix (ps2_runtime.cpp spu2AudioCallback).
void ps2xNetAudio(const int16_t *stereo, unsigned int frames)
{
    if (!stereo || !ps2xNetHosting())
    {
        g_fill = 0;
        g_opusFill = 0;
        return;
    }
    if (!g_opusTried)
        openOpus();
    if (g_opus)
    {
        for (unsigned int i = 0; i < frames; ++i)
        {
            if (g_opusFill == 0)
            {
                av_frame_make_writable(g_opusFrame);
                g_opusFrame->pts = g_opusIndex;
            }
            reinterpret_cast<float *>(g_opusFrame->data[0])[g_opusFill] = stereo[i * 2u] / 32768.0f;
            reinterpret_cast<float *>(g_opusFrame->data[1])[g_opusFill] = stereo[i * 2u + 1u] / 32768.0f;
            if (++g_opusFill == g_opusSize)
            {
                g_opusFill = 0;
                g_opusIndex += static_cast<uint32_t>(g_opusSize);
                if (avcodec_send_frame(g_opus, g_opusFrame) == 0)
                    sendOpusPackets();
            }
        }
        return;
    }
    for (unsigned int i = 0; i < frames; ++i)
    {
        g_block[g_fill * 2u] = stereo[i * 2u];
        g_block[g_fill * 2u + 1u] = stereo[i * 2u + 1u];
        if (++g_fill == kFramesPerPacket)
        {
            uint8_t packet[4 + sizeof(g_block)];
            std::memcpy(packet, &g_frameIndex, 4);
            std::memcpy(packet + 4, g_block, sizeof(g_block));
            ps2x::net::sendPacket(ps2x::net::kAudio, packet, sizeof(packet));
            g_frameIndex += kFramesPerPacket;
            g_fill = 0;
        }
    }
}
