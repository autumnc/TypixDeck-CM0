#pragma once

// 设备上有 /usr/lib/libopus.so.0(1.5.x)但没有头文件 —— 没装 opus-devel,也不打算为
// 这一个用途装。头文件里我们真正需要的只有下面这 8 个函数,而它们从 libopus 1.0 起
// 签名就没动过:OpusEncoder/OpusDecoder 是不透明结构,只以指针出现,所以这里不需要
// 知道结构体长什么样,只要符号名和参数宽度对得上。
//
// 参数类型照抄 opus_types.h:opus_int32 = int32_t,opus_int16 = int16_t。ctl 的请求号
// 照抄 opus_defines.h。
//
// 不要因为「顺手」把 opus_encode24 / opus_decode24 / OPUS_SET_EXPERT_FRAME_DURATION
// 这类更新的接口加进来 —— 设备上那份 1.5.x 未必导出了它们。这里的清单是对着
// `nm -D /usr/lib/libopus.so.0.11.1` 核过的。

#include <cstdint>

typedef int32_t opus_int32;
typedef int16_t opus_int16;

struct OpusEncoder;
struct OpusDecoder;

extern "C" {

OpusEncoder *opus_encoder_create(opus_int32 Fs, int channels, int application, int *error);
opus_int32 opus_encode(OpusEncoder *st, const opus_int16 *pcm, int frame_size, unsigned char *data,
                       opus_int32 max_data_bytes);
int opus_encoder_ctl(OpusEncoder *st, int request, ...);
void opus_encoder_destroy(OpusEncoder *st);

OpusDecoder *opus_decoder_create(opus_int32 Fs, int channels, int *error);
int opus_decode(OpusDecoder *st, const unsigned char *data, opus_int32 len, opus_int16 *pcm,
                int frame_size, int decode_fec);
int opus_decoder_ctl(OpusDecoder *st, int request, ...);
void opus_decoder_destroy(OpusDecoder *st);

const char *opus_strerror(int error);
}

#define OPUS_SET_BITRATE_REQUEST 4002
#define OPUS_SET_COMPLEXITY_REQUEST 4010
#define OPUS_SET_INBAND_FEC_REQUEST 4012
#define OPUS_SET_PACKET_LOSS_PERC_REQUEST 4014
#define OPUS_SET_SIGNAL_REQUEST 4024
#define OPUS_RESET_STATE 4028

#define OPUS_APPLICATION_VOIP 2048
#define OPUS_SIGNAL_VOICE 3001

// 60ms @ 16kHz 单声道 —— 和小智 hello 里报的 frame_duration 是同一个数。
constexpr int kOpusFrameSamples = 960;
