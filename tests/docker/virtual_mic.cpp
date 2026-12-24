// The container has no sound hardware. This stands in for a microphone: a
// PipeWire source with a steady 1 kHz tone at a quarter of full scale (-12 dB).
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <algorithm>
#include <cmath>

static pw_stream* stream;

static void process(void*)
{
    static unsigned t = 0;
    pw_buffer* b = pw_stream_dequeue_buffer(stream);
    if (!b) return;
    spa_data& d = b->buffer->datas[0];
    auto* out = static_cast<float*>(d.data);
    uint32_t n = d.maxsize / 8;
    if (b->requested) n = std::min(n, uint32_t(b->requested));
    for (uint32_t i = 0; i < n; ++i, t = (t + 1) % 48)
        out[i * 2] = out[i * 2 + 1] = float(0.25 * std::sin(2 * M_PI * t / 48));
    d.chunk->offset = 0;
    d.chunk->stride = 8;
    d.chunk->size = n * 8;
    pw_stream_queue_buffer(stream, b);
}

int main()
{
    pw_init(nullptr, nullptr);
    pw_main_loop* loop = pw_main_loop_new(nullptr);
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.process = process;
    stream = pw_stream_new_simple(pw_main_loop_get_loop(loop), "Virtual Mic",
                                  pw_properties_new(PW_KEY_MEDIA_CLASS, "Audio/Source", PW_KEY_NODE_NAME, "virtual_mic",
                                                    PW_KEY_NODE_DESCRIPTION, "Virtual Mic",
                                                    PW_KEY_PRIORITY_SESSION, "2000", nullptr),
                                  &events, nullptr);
    uint8_t buffer[1024];
    spa_pod_builder builder;
    spa_pod_builder_init(&builder, buffer, sizeof buffer);
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32;
    info.rate = 48000;
    info.channels = 2;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod* params[] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
    if (pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                          pw_stream_flags(PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS), params, 1) < 0)
        return 1;
    return pw_main_loop_run(loop) < 0;
}
