// SPDX-License-Identifier: GPL-2.0-only
#include "nvdec.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <ffnvcodec/dynlink_loader.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
}

namespace xnuvideo {
namespace {

// The driver's entry points, loaded once and kept for the life of the process.
struct Driver {
    CudaFunctions *cuda = nullptr;
    CuvidFunctions *cuvid = nullptr;
    Driver() {
        if (cuda_load_functions(&cuda, nullptr) < 0) cuda = nullptr;
        if (cuvid_load_functions(&cuvid, nullptr) < 0) cuvid = nullptr;
    }
    bool ok() const { return cuda && cuvid && cuvid->cuvidGetDecoderCaps; }
};

const Driver &driver() {
    static const Driver d;
    return d;
}

class CurrentContext {
public:
    explicit CurrentContext(CUcontext ctx) : pushed_(driver().cuda->cuCtxPushCurrent(ctx) == CUDA_SUCCESS) {}
    ~CurrentContext() {
        CUcontext old;
        if (pushed_) driver().cuda->cuCtxPopCurrent(&old);
    }
    CurrentContext(const CurrentContext &) = delete;
    CurrentContext &operator=(const CurrentContext &) = delete;
    explicit operator bool() const { return pushed_; }

private:
    bool pushed_;
};

class Decoder final : public NvdecDecoder {
public:
    ~Decoder() override {
        {
            CurrentContext current(ctx_);
            if (parser_) driver().cuvid->cuvidDestroyVideoParser(parser_);
            if (decoder_) driver().cuvid->cuvidDestroyDecoder(decoder_);
        }
        av_packet_free(&packet_);
        av_bsf_free(&bsf_);
        av_buffer_unref(&device_);
    }

    bool init(AVBufferRef *cudaDevice, bool hevc, uint32_t bitDepth, const std::vector<uint8_t> &config) {
        if (!cudaDevice || !driver().ok()) return false;
        device_ = av_buffer_ref(cudaDevice);
        packet_ = av_packet_alloc();
        if (!device_ || !packet_) return false;
        auto *hw = reinterpret_cast<AVHWDeviceContext *>(device_->data);
        ctx_ = static_cast<AVCUDADeviceContext *>(hw->hwctx)->cuda_ctx;
        codec_ = hevc ? cudaVideoCodec_HEVC : cudaVideoCodec_H264;
        if (hevc && config.size() > 21) nalLengthSize_ = (config[21] & 3u) + 1;

        CurrentContext current(ctx_);
        if (!current) return false;
        CUVIDDECODECAPS caps = {};
        caps.eCodecType = codec_;
        caps.eChromaFormat = cudaVideoChromaFormat_420;
        caps.nBitDepthMinus8 = bitDepth - 8;
        if (driver().cuvid->cuvidGetDecoderCaps(&caps) != CUDA_SUCCESS || !caps.bIsSupported) return false;

        // The parser wants start codes, and the parameter sets that MP4 keeps in the config box.
        const AVBitStreamFilter *filter = av_bsf_get_by_name(hevc ? "hevc_mp4toannexb" : "h264_mp4toannexb");
        if (!filter || av_bsf_alloc(filter, &bsf_) < 0) return false;
        bsf_->par_in->codec_type = AVMEDIA_TYPE_VIDEO;
        bsf_->par_in->codec_id = hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
        bsf_->par_in->extradata = static_cast<uint8_t *>(av_mallocz(config.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!bsf_->par_in->extradata) return false;
        memcpy(bsf_->par_in->extradata, config.data(), config.size());
        bsf_->par_in->extradata_size = int(config.size());
        if (av_bsf_init(bsf_) < 0) return false;

        CUVIDPARSERPARAMS params = {};
        params.CodecType = codec_;
        params.ulMaxNumDecodeSurfaces = 1; // onSequence returns the real number
        params.pUserData = this;
        params.pfnSequenceCallback = [](void *self, CUVIDEOFORMAT *format) {
            return static_cast<Decoder *>(self)->onSequence(*format);
        };
        params.pfnDecodePicture = [](void *self, CUVIDPICPARAMS *picture) {
            return static_cast<Decoder *>(self)->onPicture(*picture);
        };
        // No pfnDisplayPicture: that one reports pictures in display order.
        if (driver().cuvid->cuvidCreateVideoParser(&parser_, &params) != CUDA_SUCCESS) return false;
        const AVCodecParameters *par = bsf_->par_out;
        return !par->extradata_size || parse(par->extradata, size_t(par->extradata_size), 0);
    }

    int decode(const uint8_t *sample, size_t len, AVFrame *out) override {
        if (codec_ == cudaVideoCodec_HEVC && isUndecodableLeading(sample, len)) return 0;
        CurrentContext current(ctx_);
        if (!current) return -1;
        av_packet_unref(packet_);
        if (av_new_packet(packet_, int(len)) < 0) return -1;
        memcpy(packet_->data, sample, len);
        if (av_bsf_send_packet(bsf_, packet_) < 0) return -1;
        failed_ = false;
        decoded_ = false;
        for (;;) {
            const int r = av_bsf_receive_packet(bsf_, packet_);
            if (r == AVERROR(EAGAIN)) break;
            if (r < 0) return -1;
            // One sample is one picture, so the parser need not wait for the next one to see its end.
            const bool ok = parse(packet_->data, size_t(packet_->size), CUVID_PKT_ENDOFPICTURE);
            av_packet_unref(packet_);
            if (!ok) return -1;
        }
        if (failed_) return -1;
        if (!decoded_) return 0;
        return copyPicture(out) ? 1 : -1;
    }

private:
    AVBufferRef *device_ = nullptr;
    CUcontext ctx_ = nullptr;
    cudaVideoCodec codec_ = cudaVideoCodec_H264;
    AVBSFContext *bsf_ = nullptr;
    AVPacket *packet_ = nullptr;
    CUvideoparser parser_ = nullptr;
    CUvideodecoder decoder_ = nullptr;
    CUVIDEOFORMAT format_ = {};
    CUVIDPICPARAMS picture_ = {}; // the last one decoded; a sample of two fields decodes twice into one surface
    bool decoded_ = false;
    bool failed_ = false;
    size_t nalLengthSize_ = 4;
    bool sequenceStart_ = true;  // the next HEVC picture is the first one, or follows an end of sequence
    bool dropLeading_ = false;   // the last random access picture started a sequence

    // An HEVC sequence can start at a picture whose RASL pictures, which follow it, refer to ones before it.
    // The standard has a decoder drop those; NVDEC would decode them against whatever its buffers hold.
    bool isUndecodableLeading(const uint8_t *sample, size_t len) {
        bool seenPicture = false, drop = false;
        for (size_t at = 0; len - at > nalLengthSize_;) {
            size_t nal = 0;
            for (size_t i = 0; i < nalLengthSize_; ++i) nal = (nal << 8) | sample[at++];
            if (!nal || nal > len - at) break;
            const unsigned type = (sample[at] >> 1) & 0x3fu;
            if (type < 32 && !seenPicture) {
                seenPicture = true;
                if (type >= 16 && type <= 23) dropLeading_ = sequenceStart_ || type <= 18; // IRAP; 16-18: BLA
                drop = dropLeading_ && (type == 8 || type == 9);                           // RASL_N, RASL_R
                sequenceStart_ = false;
            } else if (type == 36 || type == 37) { // end of sequence, end of bitstream
                sequenceStart_ = true;
            }
            at += nal;
        }
        return drop;
    }

    bool parse(const uint8_t *data, size_t len, unsigned long flags) {
        CUVIDSOURCEDATAPACKET packet = {};
        packet.payload = data;
        packet.payload_size = len;
        packet.flags = flags;
        return driver().cuvid->cuvidParseVideoData(parser_, &packet) == CUDA_SUCCESS;
    }

    // Called for the first parameter sets and for new ones. Returns the size of the parser's picture buffer.
    int onSequence(const CUVIDEOFORMAT &f) {
        const int surfaces = std::max<int>(f.min_num_decode_surfaces, 2);
        const bool same = decoder_ && f.coded_width == format_.coded_width && f.coded_height == format_.coded_height &&
                          f.bit_depth_luma_minus8 == format_.bit_depth_luma_minus8 &&
                          f.min_num_decode_surfaces <= format_.min_num_decode_surfaces;
        const auto keep = std::max(f.min_num_decode_surfaces, same ? format_.min_num_decode_surfaces : f.min_num_decode_surfaces);
        format_ = f;
        format_.min_num_decode_surfaces = keep;
        if (same) return surfaces;

        if (decoder_) driver().cuvid->cuvidDestroyDecoder(decoder_);
        decoder_ = nullptr;
        if (f.chroma_format != cudaVideoChromaFormat_420) { failed_ = true; return 0; }
        CUVIDDECODECREATEINFO info = {};
        info.CodecType = codec_;
        info.ChromaFormat = f.chroma_format;
        info.OutputFormat = f.bit_depth_luma_minus8 ? cudaVideoSurfaceFormat_P016 : cudaVideoSurfaceFormat_NV12;
        info.bitDepthMinus8 = f.bit_depth_luma_minus8;
        info.DeinterlaceMode = cudaVideoDeinterlaceMode_Weave;
        info.ulCreationFlags = cudaVideoCreate_PreferCUVID;
        info.ulWidth = info.ulMaxWidth = info.ulTargetWidth = f.coded_width;
        info.ulHeight = info.ulMaxHeight = info.ulTargetHeight = f.coded_height;
        info.ulNumDecodeSurfaces = surfaces;
        info.ulNumOutputSurfaces = 1;
        if (driver().cuvid->cuvidCreateDecoder(&decoder_, &info) != CUDA_SUCCESS) {
            fprintf(stderr, "xnu-video: NVDEC refused %ux%u, %u bit\n",
                    f.coded_width, f.coded_height, f.bit_depth_luma_minus8 + 8u);
            decoder_ = nullptr;
            failed_ = true;
            return 0;
        }
        return surfaces;
    }

    int onPicture(CUVIDPICPARAMS &picture) {
        if (!decoder_ || driver().cuvid->cuvidDecodePicture(decoder_, &picture) != CUDA_SUCCESS) {
            failed_ = true;
            return 0;
        }
        picture_ = picture;
        decoded_ = true;
        return 1;
    }

    // Waits for the picture and copies the visible part to `out`.
    bool copyPicture(AVFrame *out) {
        const uint32_t left = uint32_t(format_.display_area.left) & ~1u, top = uint32_t(format_.display_area.top) & ~1u;
        const uint32_t width = uint32_t(format_.display_area.right) - left;
        const uint32_t height = uint32_t(format_.display_area.bottom) - top;
        const uint32_t bytes = format_.bit_depth_luma_minus8 ? 2 : 1;
        av_frame_unref(out);
        out->format = bytes == 2 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
        out->width = int(width);
        out->height = int(height);
        out->color_range = format_.video_signal_description.video_full_range_flag ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        if (av_frame_get_buffer(out, 0) < 0) return false;

        CUVIDPROCPARAMS proc = {};
        proc.progressive_frame = !picture_.field_pic_flag;
        proc.top_field_first = 1;
        CUdeviceptr surface = 0;
        unsigned int pitch = 0;
        if (driver().cuvid->cuvidMapVideoFrame(decoder_, picture_.CurrPicIdx, &surface, &pitch, &proc) != CUDA_SUCCESS)
            return false;
        auto copyPlane = [&](int plane, uint64_t firstRow, uint32_t rows) {
            CUDA_MEMCPY2D copy = {};
            copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.srcDevice = surface + firstRow * pitch;
            copy.srcPitch = pitch;
            copy.srcXInBytes = size_t(left) * bytes;
            copy.dstMemoryType = CU_MEMORYTYPE_HOST;
            copy.dstHost = out->data[plane];
            copy.dstPitch = size_t(out->linesize[plane]);
            copy.WidthInBytes = size_t(plane ? (width + 1) & ~1u : width) * bytes;
            copy.Height = rows;
            return driver().cuda->cuMemcpy2D(&copy) == CUDA_SUCCESS;
        };
        const uint64_t chroma = (uint64_t(format_.coded_height) + 1) & ~1ull; // rows of luma before the chroma plane
        const bool ok = copyPlane(0, top, height) && copyPlane(1, chroma + top / 2, (height + 1) / 2);
        driver().cuvid->cuvidUnmapVideoFrame(decoder_, surface);
        return ok;
    }
};

} // namespace

std::unique_ptr<NvdecDecoder> createNvdecDecoder(AVBufferRef *cudaDevice, bool hevc, uint32_t bitDepth,
                                                 const std::vector<uint8_t> &config) {
    auto decoder = std::make_unique<Decoder>();
    if (!decoder->init(cudaDevice, hevc, bitDepth, config)) return nullptr;
    return decoder;
}

} // namespace xnuvideo
