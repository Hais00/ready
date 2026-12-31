/* SPDX-License-Identifier: GPL-3.0-only
 * NVIDIA's video codec libraries in a process that does not own the card.
 * Started by the card's owner like cuda_probe.c (nv_uvm_test.c offline):
 *
 *   shared-owner ./nvcodec-probe ReadyGPUClient.dylib LIBEGL_NVIDIA
 *
 * It opens the driver for the codecs alone (ready_linux_nvcodec_open_v1), then
 * looks up every NVENC and NVDEC entry point through
 * ready_linux_nvcodec_symbol_v1. Built with FFmpeg's nv-codec-headers
 * (READY_NVCODEC_HEADERS) it also calls the parts that need no engine:
 * NvEncodeAPICreateInstance, cuvidGetDecoderCaps on a CUDA context, and the
 * H.264 parser on a tiny stream made here. One line per fact (NVCODEC_PROBE),
 * so the gate decides; the exit status is nonzero only when the library
 * contradicts itself (an open driver with a missing entry point, a failed
 * call that needs no card). With READY_NVCODEC_HARDWARE and an output
 * directory as second argument it also encodes and decodes on the card
 * (nvcodec_hardware.inc, Scripts/test_nvidia_lkl.py --nvcodec). */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef READY_NVCODEC_HEADERS
#include <ffnvcodec/dynlink_cuda.h>
#include <ffnvcodec/dynlink_nvcuvid.h>
#include <ffnvcodec/nvEncodeAPI.h>
#endif

static void *(*find)(const char *), *(*ready_cuda)(const char *);

static const char *const encode_names[] = {"NvEncodeAPICreateInstance", "NvEncodeAPIGetMaxSupportedVersion"};
static const char *const decode_names[] = {
    "cuvidGetDecoderCaps", "cuvidCreateDecoder", "cuvidDestroyDecoder", "cuvidDecodePicture", "cuvidGetDecodeStatus",
    "cuvidReconfigureDecoder", "cuvidMapVideoFrame64", "cuvidUnmapVideoFrame64", "cuvidCtxLockCreate", "cuvidCtxLockDestroy",
    "cuvidCtxLock", "cuvidCtxUnlock", "cuvidCreateVideoParser", "cuvidParseVideoData", "cuvidDestroyVideoParser",
    "cuvidCreateVideoSource", "cuvidDestroyVideoSource", "cuvidGetSourceVideoFormat"};

static unsigned count(const char *const *names, unsigned n, const char *kind)
{
    unsigned found = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (find(names[i])) ++found;
        else printf("NVCODEC_PROBE missing=%s kind=%s\n", names[i], kind);
    }
    return found;
}

#ifdef READY_NVCODEC_HEADERS
/* --- a one-frame H.264 stream: SPS, PPS and an IDR slice of I_PCM blocks ---
 * Baseline, 176x144 (11x9 macroblocks), every sample 0x80 so no start code can
 * appear in the payload. Only the parser reads it; nothing is decoded. */
enum { MB_W = 11, MB_H = 9 };
static unsigned char stream[64 + MB_W * MB_H * 400];
static size_t used;
static unsigned bits, pending;
static void put(unsigned value, unsigned width)
{
    while (width--) {
        pending = pending << 1 | ((value >> width) & 1);
        if (++bits == 8) { stream[used++] = (unsigned char)pending; bits = pending = 0; }
    }
}
static void ue(unsigned value)
{
    unsigned width = 0;
    for (unsigned v = value + 1; v > 1; v >>= 1) ++width;
    put(0, width);
    put(value + 1, width + 1);
}
static void align_zero(void) { while (bits) put(0, 1); }
static void trailing(void) { put(1, 1); align_zero(); }
static void start(unsigned header) { static const unsigned char code[] = {0, 0, 0, 1}; memcpy(stream + used, code, 4); used += 4; put(header, 8); }
static void make_stream(void)
{
    start(0x67);                       /* SPS, nal_ref_idc 3 */
    put(66, 8); put(0xc0, 8); put(30, 8); /* Baseline, constraint_set0/1, level 3.0 */
    ue(0); ue(0); ue(2); ue(1); put(0, 1); /* sps id, log2_max_frame_num-4, poc type 2, 1 ref, no gaps */
    ue(MB_W - 1); ue(MB_H - 1);
    put(1, 1); put(1, 1); put(0, 1); put(0, 1); /* frame_mbs_only, direct_8x8, no crop, no VUI */
    trailing();
    start(0x68);                       /* PPS */
    ue(0); ue(0); put(0, 1); put(0, 1); ue(0); ue(0); ue(0); put(0, 1); put(0, 2);
    ue(0); ue(0); ue(0);               /* se(0) is ue(0) */
    put(0, 1); put(0, 1); put(0, 1);   /* no deblocking control, no constrained intra, no redundant pic cnt */
    trailing();
    start(0x65);                       /* IDR slice, nal_ref_idc 3 */
    ue(0); ue(7); ue(0); put(0, 4); ue(0); /* first mb, I (all), pps 0, frame_num 0, idr_pic_id 0 */
    put(0, 1); put(0, 1);              /* dec_ref_pic_marking: no_output_of_prior_pics, not long term */
    ue(0);                             /* slice_qp_delta se(0) */
    for (unsigned mb = 0; mb < MB_W * MB_H; ++mb) {
        ue(25);                        /* I_PCM */
        align_zero();
        memset(stream + used, 0x80, 384);
        used += 384;
    }
    trailing();
}

static unsigned sequences, pictures, shown, width, height;
static int CUDAAPI on_sequence(void *user, CUVIDEOFORMAT *format)
{
    (void)user;
    ++sequences;
    width = format->coded_width;
    height = format->coded_height;
    return format->min_num_decode_surfaces ? format->min_num_decode_surfaces : 1;
}
static int CUDAAPI on_picture(void *user, CUVIDPICPARAMS *picture) { (void)user; (void)picture; ++pictures; return 1; }
static int CUDAAPI on_display(void *user, CUVIDPARSERDISPINFO *info) { (void)user; if (info) ++shown; return 1; }

static int engines(void)
{
    NV_ENCODE_API_FUNCTION_LIST list = {.version = NV_ENCODE_API_FUNCTION_LIST_VER};
    const NVENCSTATUS created = ((NVENCSTATUS (*)(NV_ENCODE_API_FUNCTION_LIST *))find("NvEncodeAPICreateInstance"))(&list);
    unsigned filled = 0;
    for (void **p = (void **)&list.nvEncOpenEncodeSession; p <= (void **)&list.nvEncLookaheadPicture; ++p) filled += *p != NULL;
    printf("NVCODEC_PROBE create_instance=%d api=%u.%u functions=%u open_session=%d\n", created, NVENCAPI_MAJOR_VERSION,
           NVENCAPI_MINOR_VERSION, filled, list.nvEncOpenEncodeSessionEx != NULL);
    if (created != NV_ENC_SUCCESS || !list.nvEncOpenEncodeSessionEx) return 21;

    /* The parser is CPU code: it calls back here for the sequence, the picture to decode and the one to show. */
    make_stream();
    CUVIDPARSERPARAMS params = {.CodecType = cudaVideoCodec_H264, .ulMaxNumDecodeSurfaces = 1, .pfnSequenceCallback = on_sequence,
                                .pfnDecodePicture = on_picture, .pfnDisplayPicture = on_display};
    CUvideoparser parser = NULL;
    const CUresult made = ((tcuvidCreateVideoParser *)find("cuvidCreateVideoParser"))(&parser, &params);
    CUVIDSOURCEDATAPACKET packet = {.flags = CUVID_PKT_ENDOFSTREAM, .payload_size = used, .payload = stream};
    const CUresult parsed = made ? made : ((tcuvidParseVideoData *)find("cuvidParseVideoData"))(parser, &packet);
    const CUresult destroyed = parser ? ((tcuvidDestroyVideoParser *)find("cuvidDestroyVideoParser"))(parser) : (CUresult)1; /* CUDA_ERROR_INVALID_VALUE */
    printf("NVCODEC_PROBE parser=%d parse=%d destroy=%d bytes=%zu sequences=%u size=%ux%u pictures=%u shown=%u\n", made, parsed,
           destroyed, used, sequences, width, height, pictures, shown);
    if (made || parsed || destroyed) return 22;

    /* Decoder capabilities need a CUDA context. On a made-up card the answer is the simulation's: printed, not required. */
    tcuInit *init = (tcuInit *)ready_cuda("cuInit");
    tcuDeviceGet *device_get = (tcuDeviceGet *)ready_cuda("cuDeviceGet");
    tcuCtxCreate_v2 *context_create = (tcuCtxCreate_v2 *)ready_cuda("cuCtxCreate_v2");
    tcuCtxDestroy_v2 *context_destroy = (tcuCtxDestroy_v2 *)ready_cuda("cuCtxDestroy_v2");
    if (!init || !device_get || !context_create || !context_destroy) return 23;
    CUdevice device = 0;
    CUcontext context = NULL;
    CUresult rc = init(0);
    if (!rc) rc = device_get(&device, 0);
    if (!rc) rc = context_create(&context, 0, device);
    printf("NVCODEC_PROBE cuda_context=%d\n", rc);
    if (rc) return 24;
    static const struct { cudaVideoCodec codec; const char *name; } codecs[] = {
        {cudaVideoCodec_H264, "h264"}, {cudaVideoCodec_HEVC, "hevc"}, {cudaVideoCodec_AV1, "av1"}};
    for (unsigned i = 0; i < sizeof(codecs) / sizeof(codecs[0]); ++i) {
        CUVIDDECODECAPS caps = {.eCodecType = codecs[i].codec, .eChromaFormat = cudaVideoChromaFormat_420, .nBitDepthMinus8 = 0};
        const CUresult got = ((tcuvidGetDecoderCaps *)find("cuvidGetDecoderCaps"))(&caps);
        printf("NVCODEC_PROBE decoder_caps codec=%s result=%d supported=%u engines=%u max=%ux%u\n", codecs[i].name, got,
               caps.bIsSupported, caps.nNumNVDECs, caps.nMaxWidth, caps.nMaxHeight);
    }
    rc = context_destroy(context);
    printf("NVCODEC_PROBE cuda_destroy=%d\n", rc);
    return rc ? 25 : 0;
}
#endif
#ifdef READY_NVCODEC_HARDWARE
#include "nvcodec_hardware.inc"
#endif

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2 && argc != 3) return 64;
#ifndef READY_NVCODEC_HARDWARE
    if (argc == 3) return 64;
#endif
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!library) { printf("NVCODEC_PROBE load=%s\n", dlerror()); return 65; }
    int (*open_codecs)(void) = (int (*)(void))dlsym(library, "ready_linux_nvcodec_open_v1");
    find = (void *(*)(const char *))dlsym(library, "ready_linux_nvcodec_symbol_v1");
    ready_cuda = (void *(*)(const char *))dlsym(library, "ready_linux_cuda_symbol_v1");
    if (!open_codecs || !find || !ready_cuda) { printf("NVCODEC_PROBE exports=0\n"); return 66; }
    /* Nothing before the driver is open. */
    const int early = find("NvEncodeAPIGetMaxSupportedVersion") || find("cuvidGetDecoderCaps");
    const int opened = open_codecs();
    const unsigned encode = count(encode_names, sizeof(encode_names) / sizeof(encode_names[0]), "nvenc");
    const unsigned decode = count(decode_names, sizeof(decode_names) / sizeof(decode_names[0]), "nvdec");
    printf("NVCODEC_PROBE open=%d early=%d cuda=%d nvenc=%u/%zu nvdec=%u/%zu\n", opened, early, ready_cuda("cuInit") != NULL, encode,
           sizeof(encode_names) / sizeof(encode_names[0]), decode, sizeof(decode_names) / sizeof(decode_names[0]));
    if (early) return 67;
    if (opened) {
        /* No codec libraries: none of their names may resolve. */
        const int result = encode || decode ? 68 : 0;
        printf("NVCODEC_PROBE done=%d\n", result);
        return result;
    }
    if (encode != sizeof(encode_names) / sizeof(encode_names[0]) || decode != sizeof(decode_names) / sizeof(decode_names[0])) return 69;
    uint32_t version = 0;
    const int status = ((int (*)(uint32_t *))find("NvEncodeAPIGetMaxSupportedVersion"))(&version);
    printf("NVCODEC_PROBE max_version status=%d value=0x%x api=%u.%u\n", status, version, version >> 4, version & 0xf);
    int result = status ? 20 : 0;
#ifdef READY_NVCODEC_HEADERS
    if (!result) result = engines();
#endif
#ifdef READY_NVCODEC_HARDWARE
    /* The output directory: the second argument, or NVCODEC_PROBE_OUTPUT where the owner passes no arguments (the simulator). */
    const char *output = argc == 3 ? argv[2] : getenv("NVCODEC_PROBE_OUTPUT");
    if (!result && output) {
        /* The made-up card of nv_uvm_test.c: the open RM there, as on a card, has no encoder sessions (encode 33). */
        const bool simulated = getenv("CUDA_PROBE_SIMULATED") != NULL;
        const int encoded = hw_encode(output), decoded = hw_decode(output, simulated); /* each on its own context */
        printf("NVCODEC_HW done encode=%d decode=%d simulated=%d\n", encoded, decoded, simulated);
        result = simulated ? decoded : encoded ? encoded : decoded;
        if (simulated) { /* the decoder still waits for the engine: no destructor may run (nvcodec_hardware.inc) */
            printf("NVCODEC_PROBE done=%d\n", result);
            fflush(stdout);
            _exit(result);
        }
    }
#endif
    printf("NVCODEC_PROBE done=%d\n", result);
    return result;
}
