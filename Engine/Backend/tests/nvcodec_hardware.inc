/* SPDX-License-Identifier: GPL-3.0-only
 * The card part of nvcodec_probe.c (READY_NVCODEC_HARDWARE, with FFmpeg's
 * nv-codec-headers and tests/video/h264_pcm.c), started by the owner:
 *
 *   ReadyGPUOwner --program LIBVULKAN ReadyGPUOwner.dylib nvcodec-probe ReadyGPUClient.dylib OUTDIR
 *
 * NVENC: a session on a CUDA context encodes NVCODEC_FRAMES synthetic NV12
 * pictures to H.264 (IPP, constant QP) and writes OUTDIR/nvenc.h264 next to
 * the source pictures (OUTDIR/nvenc_source.nv12); the host checks the stream
 * with ffmpeg afterwards. NVDEC: the I_PCM test stream of tests/video is
 * decoded through the parser and cuvidCreateDecoder, every picture is copied
 * back and compared byte for byte with the one the stream was made from
 * (OUTDIR/nvdec.nv12 keeps them). One NVCODEC_HW line per step.
 *
 * On the made-up card of nv_uvm_test.c (CUDA_PROBE_SIMULATED) no engine runs: the
 * decoder is created and one picture goes through decode and display, whose
 * pixels are not compared; the simulator writes none. The decoder then waits for
 * the engine's completion (a TRAP semaphore, RM's nonstall event), which the
 * simulator does not send: parser, decoder and context stay, and the owner takes
 * them back when the process ends (nvcodec_probe.c leaves with _exit). */
#include "h264_pcm.h"

enum { NVCODEC_WIDTH = 256, NVCODEC_HEIGHT = 128, NVCODEC_FRAMES = 8, NVCODEC_QP = 24 };

#define CUDA_CALL(name) ((t##name *)ready_cuda(#name))
#define CUVID_CALL(name) ((t##name *)find(#name))

static int hw_step(const char *what, int result)
{
    printf("NVCODEC_HW step=%s result=%d\n", what, result);
    return result;
}

static FILE *hw_file(const char *outdir, const char *name)
{
    char path[1024];
    if ((size_t)snprintf(path, sizeof(path), "%s/%s", outdir, name) >= sizeof(path)) return NULL;
    return fopen(path, "wb");
}

/* A picture that changes from frame to frame in luma and chroma: gradients plus a moving square. */
static void hw_picture(uint8_t *nv12, unsigned frame)
{
    for (unsigned y = 0; y < NVCODEC_HEIGHT; ++y)
        for (unsigned x = 0; x < NVCODEC_WIDTH; ++x) {
            const bool square = x - frame * 8 < 48 && y - frame * 4 < 48;
            nv12[y * NVCODEC_WIDTH + x] = square ? 235 : (uint8_t)(16 + (x + y + frame * 3) % 200);
        }
    uint8_t *uv = nv12 + NVCODEC_WIDTH * NVCODEC_HEIGHT;
    for (unsigned y = 0; y < NVCODEC_HEIGHT / 2; ++y)
        for (unsigned x = 0; x < NVCODEC_WIDTH / 2; ++x) {
            uv[y * NVCODEC_WIDTH + 2 * x] = (uint8_t)(64 + (x * 2 + frame * 5) % 128);
            uv[y * NVCODEC_WIDTH + 2 * x + 1] = (uint8_t)(64 + (y * 2 + frame * 7) % 128);
        }
}

static int hw_encode(const char *outdir)
{
    NV_ENCODE_API_FUNCTION_LIST api = {.version = NV_ENCODE_API_FUNCTION_LIST_VER};
    if (hw_step("encode_instance", ((NVENCSTATUS (*)(NV_ENCODE_API_FUNCTION_LIST *))find("NvEncodeAPICreateInstance"))(&api)))
        return 30;
    CUcontext context = NULL;
    CUdevice device = 0;
    if (hw_step("encode_cuda", CUDA_CALL(cuDeviceGet)(&device, 0) || CUDA_CALL(cuCtxCreate_v2)(&context, 0, device))) return 31;
    int result = 0;
    void *encoder = NULL;
    CUdeviceptr frame = 0;
    size_t pitch = 0;
    NV_ENC_REGISTER_RESOURCE registered = {.version = NV_ENC_REGISTER_RESOURCE_VER};
    NV_ENC_CREATE_BITSTREAM_BUFFER output = {.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER};
    uint8_t *source = malloc(NVCODEC_WIDTH * NVCODEC_HEIGHT * 3 / 2), *staged = NULL;
    FILE *stream = hw_file(outdir, "nvenc.h264"), *sources = hw_file(outdir, "nvenc_source.nv12");
    size_t bytes = 0;
    unsigned written = 0;
    if (!source || !stream || !sources) { result = 32; goto done; }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER,
                                                 .deviceType = NV_ENC_DEVICE_TYPE_CUDA, .device = context,
                                                 .apiVersion = NVENCAPI_VERSION};
    if (hw_step("encode_session", api.nvEncOpenEncodeSessionEx(&open, &encoder))) { encoder = NULL; result = 33; goto done; }
    NV_ENC_PRESET_CONFIG preset = {.version = NV_ENC_PRESET_CONFIG_VER, .presetCfg = {.version = NV_ENC_CONFIG_VER}};
    if (hw_step("encode_preset", api.nvEncGetEncodePresetConfigEx(encoder, NV_ENC_CODEC_H264_GUID, NV_ENC_PRESET_P4_GUID,
                                                                  NV_ENC_TUNING_INFO_LOW_LATENCY, &preset))) { result = 34; goto done; }
    NV_ENC_CONFIG config = preset.presetCfg;
    config.version = NV_ENC_CONFIG_VER;
    config.profileGUID = NV_ENC_H264_PROFILE_MAIN_GUID;
    config.gopLength = NVCODEC_FRAMES;
    config.frameIntervalP = 1;
    config.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
    config.rcParams.constQP = (NV_ENC_QP){NVCODEC_QP, NVCODEC_QP, NVCODEC_QP};
    config.encodeCodecConfig.h264Config.idrPeriod = NVCODEC_FRAMES;
    config.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
    NV_ENC_INITIALIZE_PARAMS init = {.version = NV_ENC_INITIALIZE_PARAMS_VER, .encodeGUID = NV_ENC_CODEC_H264_GUID,
                                     .presetGUID = NV_ENC_PRESET_P4_GUID, .encodeWidth = NVCODEC_WIDTH,
                                     .encodeHeight = NVCODEC_HEIGHT, .darWidth = NVCODEC_WIDTH, .darHeight = NVCODEC_HEIGHT,
                                     .frameRateNum = 30, .frameRateDen = 1, .enablePTD = 1, .encodeConfig = &config,
                                     .maxEncodeWidth = NVCODEC_WIDTH, .maxEncodeHeight = NVCODEC_HEIGHT,
                                     .tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY};
    if (hw_step("encode_initialize", api.nvEncInitializeEncoder(encoder, &init))) { result = 35; goto done; }

    /* The input picture lives in CUDA memory the client allocates and registers (NvEncoderCuda's way). */
    if (hw_step("encode_input", CUDA_CALL(cuMemAllocPitch_v2)(&frame, &pitch, NVCODEC_WIDTH, NVCODEC_HEIGHT * 3 / 2, 16))) {
        frame = 0; result = 36; goto done;
    }
    staged = calloc(1, pitch * NVCODEC_HEIGHT * 3 / 2);
    registered = (NV_ENC_REGISTER_RESOURCE){.version = NV_ENC_REGISTER_RESOURCE_VER,
                                            .resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR,
                                            .width = NVCODEC_WIDTH, .height = NVCODEC_HEIGHT, .pitch = (uint32_t)pitch,
                                            .resourceToRegister = (void *)(uintptr_t)frame,
                                            .bufferFormat = NV_ENC_BUFFER_FORMAT_NV12, .bufferUsage = NV_ENC_INPUT_IMAGE};
    if (!staged || hw_step("encode_register", api.nvEncRegisterResource(encoder, &registered))) {
        registered.registeredResource = NULL; result = 37; goto done;
    }
    if (hw_step("encode_bitstream", api.nvEncCreateBitstreamBuffer(encoder, &output))) {
        output.bitstreamBuffer = NULL; result = 38; goto done;
    }
    for (unsigned k = 0; k < NVCODEC_FRAMES && !result; ++k) {
        hw_picture(source, k);
        fwrite(source, 1, NVCODEC_WIDTH * NVCODEC_HEIGHT * 3 / 2, sources);
        for (unsigned row = 0; row < NVCODEC_HEIGHT * 3 / 2; ++row)
            memcpy(staged + row * pitch, source + row * NVCODEC_WIDTH, NVCODEC_WIDTH);
        if (CUDA_CALL(cuMemcpyHtoD_v2)(frame, staged, pitch * NVCODEC_HEIGHT * 3 / 2)) { result = hw_step("encode_upload", 39); break; }
        NV_ENC_MAP_INPUT_RESOURCE map = {.version = NV_ENC_MAP_INPUT_RESOURCE_VER, .registeredResource = registered.registeredResource};
        if (hw_step("encode_map", api.nvEncMapInputResource(encoder, &map))) { result = 40; break; }
        NV_ENC_PIC_PARAMS picture = {.version = NV_ENC_PIC_PARAMS_VER, .inputWidth = NVCODEC_WIDTH, .inputHeight = NVCODEC_HEIGHT,
                                     .inputPitch = (uint32_t)pitch, .inputBuffer = map.mappedResource,
                                     .bufferFmt = map.mappedBufferFmt, .outputBitstream = output.bitstreamBuffer,
                                     .pictureStruct = NV_ENC_PIC_STRUCT_FRAME, .inputTimeStamp = k};
        const NVENCSTATUS encoded = api.nvEncEncodePicture(encoder, &picture);
        printf("NVCODEC_HW encode frame=%u status=%d\n", k, encoded);
        if (!encoded) {
            NV_ENC_LOCK_BITSTREAM lock = {.version = NV_ENC_LOCK_BITSTREAM_VER, .outputBitstream = output.bitstreamBuffer};
            if (hw_step("encode_lock", api.nvEncLockBitstream(encoder, &lock))) result = 41;
            else {
                printf("NVCODEC_HW encoded frame=%u bytes=%u type=%d\n", k, lock.bitstreamSizeInBytes, lock.pictureType);
                fwrite(lock.bitstreamBufferPtr, 1, lock.bitstreamSizeInBytes, stream);
                bytes += lock.bitstreamSizeInBytes;
                ++written;
                api.nvEncUnlockBitstream(encoder, output.bitstreamBuffer);
            }
        } else if (encoded != NV_ENC_ERR_NEED_MORE_INPUT) result = 42; /* IPP with PTD: one picture out per picture in */
        api.nvEncUnmapInputResource(encoder, map.mappedResource);
    }
    if (!result) {
        NV_ENC_PIC_PARAMS end = {.version = NV_ENC_PIC_PARAMS_VER, .encodePicFlags = NV_ENC_PIC_FLAG_EOS};
        hw_step("encode_end", api.nvEncEncodePicture(encoder, &end));
    }
done:
    if (output.bitstreamBuffer) api.nvEncDestroyBitstreamBuffer(encoder, output.bitstreamBuffer);
    if (registered.registeredResource) api.nvEncUnregisterResource(encoder, registered.registeredResource);
    if (encoder) hw_step("encode_destroy", api.nvEncDestroyEncoder(encoder));
    if (frame) CUDA_CALL(cuMemFree_v2)(frame);
    if (stream) fclose(stream);
    if (sources) fclose(sources);
    free(source);
    free(staged);
    hw_step("encode_cuda_destroy", CUDA_CALL(cuCtxDestroy_v2)(context));
    printf("NVCODEC_HW encode frames=%u written=%u bytes=%zu width=%u height=%u qp=%u result=%d\n", NVCODEC_FRAMES, written, bytes,
           NVCODEC_WIDTH, NVCODEC_HEIGHT, NVCODEC_QP, result);
    return result || written != NVCODEC_FRAMES ? (result ? result : 43) : 0;
}

/* --- NVDEC: the decode test stream, back to the pictures it was made from --- */
typedef struct {
    CUvideodecoder decoder;
    CUVIDDECODECREATEINFO info;
    const H264PcmStream *stream;
    FILE *out;
    uint8_t *picture;
    unsigned decoded, shown, wrong, failed;
} HwDecode;

static int CUDAAPI hw_sequence(void *user, CUVIDEOFORMAT *format)
{
    HwDecode *d = user;
    if (d->decoder) return 1;
    const unsigned surfaces = format->min_num_decode_surfaces > 4 ? format->min_num_decode_surfaces : 4;
    d->info = (CUVIDDECODECREATEINFO){.ulWidth = format->coded_width, .ulHeight = format->coded_height,
                                      .ulNumDecodeSurfaces = surfaces, .CodecType = format->codec,
                                      .ChromaFormat = format->chroma_format, .ulCreationFlags = cudaVideoCreate_Default,
                                      .bitDepthMinus8 = format->bit_depth_luma_minus8, .ulMaxWidth = format->coded_width,
                                      .ulMaxHeight = format->coded_height, .OutputFormat = cudaVideoSurfaceFormat_NV12,
                                      .DeinterlaceMode = cudaVideoDeinterlaceMode_Weave,
                                      .ulTargetWidth = (tcu_ulong)(format->display_area.right - format->display_area.left),
                                      .ulTargetHeight = (tcu_ulong)(format->display_area.bottom - format->display_area.top),
                                      .ulNumOutputSurfaces = 2};
    d->info.display_area.left = (short)format->display_area.left;
    d->info.display_area.top = (short)format->display_area.top;
    d->info.display_area.right = (short)format->display_area.right;
    d->info.display_area.bottom = (short)format->display_area.bottom;
    const CUresult made = CUVID_CALL(cuvidCreateDecoder)(&d->decoder, &d->info);
    printf("NVCODEC_HW decoder coded=%ux%u target=%lux%lu surfaces=%u result=%d\n", format->coded_width, format->coded_height,
           (unsigned long)d->info.ulTargetWidth, (unsigned long)d->info.ulTargetHeight, surfaces, made);
    if (made) { d->decoder = NULL; d->failed = 1; return 0; }
    return (int)surfaces;
}

static int CUDAAPI hw_decode_picture(void *user, CUVIDPICPARAMS *picture)
{
    HwDecode *d = user;
    const CUresult rc = d->decoder ? CUVID_CALL(cuvidDecodePicture)(d->decoder, picture) : (CUresult)3; /* CUDA_ERROR_NOT_INITIALIZED */
    if (rc) { printf("NVCODEC_HW decode picture=%u result=%d\n", d->decoded, rc); d->failed = 1; return 0; }
    ++d->decoded;
    return 1;
}

static int CUDAAPI hw_display(void *user, CUVIDPARSERDISPINFO *info)
{
    HwDecode *d = user;
    if (!info || !d->decoder) return 1;
    CUVIDPROCPARAMS process = {.progressive_frame = info->progressive_frame, .top_field_first = info->top_field_first};
    unsigned long long surface = 0;
    unsigned int pitch = 0;
    CUresult rc = CUVID_CALL(cuvidMapVideoFrame64)(d->decoder, info->picture_index, &surface, &pitch, &process);
    if (!rc) {
        /* NV12: luma, then the interleaved chroma below the surface's luma rows. */
        const size_t height = d->info.ulTargetHeight, width = d->info.ulTargetWidth;
        CUDA_MEMCPY2D luma = {.srcMemoryType = CU_MEMORYTYPE_DEVICE, .srcDevice = (CUdeviceptr)surface, .srcPitch = pitch,
                              .dstMemoryType = CU_MEMORYTYPE_HOST, .dstHost = d->picture, .dstPitch = width,
                              .WidthInBytes = width, .Height = height};
        CUDA_MEMCPY2D chroma = luma;
        chroma.srcDevice = (CUdeviceptr)(surface + (unsigned long long)pitch * ((height + 1) & ~(size_t)1));
        chroma.dstHost = d->picture + width * height;
        chroma.Height = height / 2;
        rc = CUDA_CALL(cuMemcpy2D_v2)(&luma);
        if (!rc) rc = CUDA_CALL(cuMemcpy2D_v2)(&chroma);
        CUVID_CALL(cuvidUnmapVideoFrame64)(d->decoder, surface);
    }
    const unsigned k = d->shown++;
    unsigned wrong = 0;
    if (!rc && k < PCM_FRAMES)
        for (size_t i = 0; i < PCM_FRAME_BYTES; ++i) wrong += d->picture[i] != d->stream->expected[(size_t)k * PCM_FRAME_BYTES + i];
    if (rc || k >= PCM_FRAMES) wrong = PCM_FRAME_BYTES;
    d->wrong += wrong;
    if (d->out) fwrite(d->picture, 1, PCM_FRAME_BYTES, d->out);
    printf("NVCODEC_HW shown picture=%u index=%d result=%d wrong=%u\n", k, info->picture_index, rc, wrong);
    return 1;
}

static int hw_decode(const char *outdir, bool simulated)
{
    const unsigned frames = simulated ? 1 : PCM_FRAMES;
    H264PcmStream stream;
    if (!h264_pcm_stream(&stream)) return hw_step("decode_stream", 50);
    size_t size = stream.sps_size + stream.pps_size, at = 0;
    for (unsigned k = 0; k < frames; ++k) size += stream.frame[k].size;
    uint8_t *data = malloc(size);
    HwDecode d = {.stream = &stream, .out = hw_file(outdir, "nvdec.nv12"), .picture = malloc(PCM_FRAME_BYTES)};
    CUcontext context = NULL;
    CUdevice device = 0;
    int result = 0;
    if (!data || !d.picture) { result = 51; goto done; }
    memcpy(data + at, stream.sps_nal, stream.sps_size); at += stream.sps_size;
    memcpy(data + at, stream.pps_nal, stream.pps_size); at += stream.pps_size;
    for (unsigned k = 0; k < frames; ++k) { memcpy(data + at, stream.frame[k].nal, stream.frame[k].size); at += stream.frame[k].size; }
    if (hw_step("decode_cuda", CUDA_CALL(cuDeviceGet)(&device, 0) || CUDA_CALL(cuCtxCreate_v2)(&context, 0, device))) { result = 52; goto done; }
    CUVIDDECODECAPS caps = {.eCodecType = cudaVideoCodec_H264, .eChromaFormat = cudaVideoChromaFormat_420};
    const CUresult asked = CUVID_CALL(cuvidGetDecoderCaps)(&caps);
    printf("NVCODEC_HW decode_caps result=%d supported=%u engines=%u max=%ux%u\n", asked, caps.bIsSupported, caps.nNumNVDECs,
           caps.nMaxWidth, caps.nMaxHeight);
    if (asked || !caps.bIsSupported) { result = 53; goto destroy; }
    CUVIDPARSERPARAMS params = {.CodecType = cudaVideoCodec_H264, .ulMaxNumDecodeSurfaces = 4, .ulMaxDisplayDelay = 0,
                                .pUserData = &d, .pfnSequenceCallback = hw_sequence, .pfnDecodePicture = hw_decode_picture,
                                .pfnDisplayPicture = hw_display};
    CUvideoparser parser = NULL;
    if (hw_step("decode_parser", CUVID_CALL(cuvidCreateVideoParser)(&parser, &params))) { result = 54; goto destroy; }
    CUVIDSOURCEDATAPACKET packet = {.flags = CUVID_PKT_ENDOFSTREAM, .payload_size = size, .payload = data};
    hw_step("decode_parse", CUVID_CALL(cuvidParseVideoData)(parser, &packet));
    if (simulated) {
        if (d.failed || d.decoded != frames || d.shown != frames) result = 55;
        goto done;
    }
    CUVID_CALL(cuvidDestroyVideoParser)(parser);
    if (d.decoder) hw_step("decode_destroy", CUVID_CALL(cuvidDestroyDecoder)(d.decoder));
    if (d.failed || d.decoded != frames || d.shown != frames || (d.wrong && !simulated)) result = 55;
destroy:
    hw_step("decode_cuda_destroy", CUDA_CALL(cuCtxDestroy_v2)(context));
done:
    printf("NVCODEC_HW decode frames=%u decoded=%u shown=%u wrong=%u compared=%d result=%d\n", frames, d.decoded, d.shown,
           d.wrong, !simulated, result);
    if (d.out) fclose(d.out);
    free(d.picture);
    free(data);
    h264_pcm_stream_free(&stream);
    return result;
}

#undef CUDA_CALL
#undef CUVID_CALL
