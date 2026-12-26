// SPDX-License-Identifier: GPL-2.0-only
// NVDEC decoder for H.264 and HEVC that returns each picture as soon as its sample is decoded.
//
// VideoToolbox hands pictures out in decode order, one per sample, and a synchronous client waits for each
// one before it sends the next sample. FFmpeg's decoders reorder: they hold the first pictures of a stream
// with B-frames until later samples arrive, which never do. So this drives NVIDIA's parser and decoder itself.
#pragma once
#include <stdint.h>
#include <memory>
#include <vector>

struct AVBufferRef;
struct AVFrame;

namespace xnuvideo {

class NvdecDecoder {
public:
    virtual ~NvdecDecoder() = default;
    // Decodes one length-prefixed sample. Returns 1 with the picture in `out` (NV12 or P010, cropped),
    // 0 if the sample has none (an HEVC picture that depends on frames before the first one), or -1.
    virtual int decode(const uint8_t *sample, size_t len, AVFrame *out) = 0;
};

// `config` is the avcC or hvcC box. Returns null if the GPU cannot decode the stream.
std::unique_ptr<NvdecDecoder> createNvdecDecoder(AVBufferRef *cudaDevice, bool hevc, uint32_t bitDepth,
                                                 const std::vector<uint8_t> &config);

} // namespace xnuvideo
