// SPDX-License-Identifier: GPL-3.0-only
// CPU-only Qt scene test. Adopt an instance created directly by the supplied
// SwiftShader ICD. No Vulkan loader, WSI, display service or Ready app.
#include "../ReadyDisplayHDR.h"
#include "../ReadyWebSurface.h"
#include <QtCore/qfloat16.h>
#include <QtGui/QGuiApplication>
#include <QtGui/QVulkanFunctions>
#include <QtQuick/QQuickGraphicsDevice>
#include <QtQuick/QQuickRenderControl>
#include <private/qvulkaninstance_p.h>
#include <qpa/qplatformvulkaninstance.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <dlfcn.h>

namespace {

void require(bool ok, const char* message)
{
    if (!ok) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}

class SoftwareInstance final : public QPlatformVulkanInstance {
    PFN_vkGetInstanceProcAddr resolve;
    VkInstance handle = VK_NULL_HANDLE;
public:
    explicit SoftwareInstance(PFN_vkGetInstanceProcAddr get) : resolve(get) {}
    ~SoftwareInstance() override
    {
        if (handle)
            reinterpret_cast<PFN_vkDestroyInstance>(resolve(handle, "vkDestroyInstance"))(handle, nullptr);
    }
    void createOrAdoptInstance() override
    {
        const auto create = reinterpret_cast<PFN_vkCreateInstance>(resolve(nullptr, "vkCreateInstance"));
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = &app;
        require(create, "SwiftShader vkCreateInstance");
        auto status = create(&info, nullptr, &handle);
        if (status != VK_SUCCESS) std::fprintf(stderr, "vkCreateInstance failed: %d\n", int(status));
        require(status == VK_SUCCESS, "SwiftShader instance");
    }
    PFN_vkVoidFunction getInstanceProcAddr(const char *name) override { return resolve(handle, name); }
    VkInstance vkInstance() const override { return handle; }
    bool isValid() const override { return handle != VK_NULL_HANDLE; }
    VkResult errorCode() const override { return isValid() ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED; }
    QVersionNumber supportedApiVersion() const override { return QVersionNumber(1, 3); }
    QVulkanInfoVector<QVulkanLayer> supportedLayers() const override { return {}; }
    QVulkanInfoVector<QVulkanExtension> supportedExtensions() const override { return {}; }
    QByteArrayList enabledLayers() const override { return {}; }
    QByteArrayList enabledExtensions() const override { return {}; }
    bool supportsPresent(VkPhysicalDevice, uint32_t, QWindow*) override { return false; }
};

class PageRenderer final : public ReadyLibraryRenderer {
public:
    QRhiTexture* picture = nullptr;
    bool extended = true;
    bool wide = false;
    unsigned releases = 0;

    int page(uint64_t stream, ReadyLibraryPicture &out) override
    {
        if (!picture || stream != 1) return -95;
        auto native = picture->nativeTexture();
        out = {native.object, native.layout, picture->pixelSize(), !wide, wide};
        return 0;
    }
    void leavePage(uint64_t id) override { require(id == 1, "wrong stream"); ++releases; }
    bool hdrOutput() const override { return extended; }
    QSGRendererInterface::GraphicsApi api() const override { return QSGRendererInterface::Vulkan; }
    void attach(QQuickWindow&) override {}
    void resize(QRhi*, QSize) override {}
    QRhiTextureRenderTarget* begin() override { return nullptr; }
    void record(QRhi*, QRhiCommandBuffer&) override {}
    void present(uint64_t) override {}
    void release() override {}
};

uint32_t pq(double nits)
{
    const double v = std::pow(nits / 10000.0, 2610.0 / 16384);
    return std::lround(1023 * std::pow((3424.0/4096 + 2413.0/128*v)/(1 + 2392.0/128*v), 2523.0/32));
}

constexpr int width = 64, height = 16;
const QSize extent(width, height);

uint32_t pixel(const QByteArray &frame, int x, int y = height / 2)
{
    require(frame.size() == width * height * 4, "incomplete readback");
    uint32_t word;
    std::memcpy(&word, frame.constData() + 4*(width*y+x), sizeof(word));
    return word;
}

// SDR page uses BT.2020 primaries with an sRGB transfer. The gray near
// white distinguishes correct handling from HDR's highlight roll-off.
using RGB = std::array<int, 3>;
constexpr std::array<RGB, 8> wideColors = {{{0,0,0}, {512,512,512}, {944,944,944}, {1023,1023,1023},
    {1023,0,0}, {0,1023,0}, {0,0,1023}, {650,540,470}}};

// Reference conversion directly from the source primaries to the output.
// The scene shader instead passes through a signed half-float sRGB target.
double signal(const RGB &source, int space, int component)
{
    static constexpr double matrices[3][3][3] = {
        {{1.660491,-0.587641,-0.072850}, {-0.124550,1.132900,-0.008350}, {-0.018151,-0.100579,1.118730}},
        {{1.343578,-0.282180,-0.061399}, {-0.065297,1.075788,-0.010491}, {0.002822,-0.019599,1.016777}},
        {{1,0,0}, {0,1,0}, {0,0,1}}
    };
    double v = 0;
    for (int i = 0; i < 3; ++i) {
        double x = source[i] / 1023.;
        v += matrices[space-1][component][i] * (x <= 0.04045 ? x/12.92 : std::pow((x + 0.055)/1.055, 2.4));
    }
    v = std::clamp(v, 0., 1.);
    if (space == 3)
        return v < 0.0181 ? 4.5*v : 1.0993*std::pow(v, 0.45) - 0.0993;
    return v <= 0.0031308 ? 12.92*v : 1.055*std::pow(v, 1./2.4) - 0.055;
}

void checkWide(const QByteArray &frame, int depth, int space, bool dither)
{
    const int max = (1 << depth) - 1;
    const auto opaque = depth == 8 ? 0xffu : 3u;
    int low = max, high = 0;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint32_t word = pixel(frame, x, y);
            require((word >> (3*depth)) == opaque, "SDR padding");
            auto &rgb = wideColors[x/8];
            int b = word & max;
            for (int c = 0; c < 3; ++c) {
                int value = (word >> ((2-c)*depth)) & max;
                double ideal = signal(rgb, space, c) * max;
                require(std::abs(value - ideal) <= (depth == 8 ? 1.1 : 2.0), "SDR primaries or transfer mismatch");
                if (x < 32)
                    require(value == b, "gray ramp acquired a tint");
            }
            if (x/8 == 2) {
                low = std::min(low, b);
                high = std::max(high, b);
            }
            if (y >= 8) require(word == pixel(frame,x,y-8), "dither tile changed");
        }
    }
    if (!dither)
        require(high == low, "unexpected dither");
    else if (space == 3 || depth == 8)
        require(high == low+1, "expected adjacent dither levels");
    std::printf("SDR depth=%d space=%d dither=%d gray=%d..%d\n", depth, space, dither, low, high);
}

void exercise(QVulkanInstance &vk, QRhi *rhi, const QString &path)
{
    PageRenderer renderer;
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setVulkanInstance(&vk);
    window.setGraphicsDevice(QQuickGraphicsDevice::fromRhi(rhi));
    window.resize(extent);
    window.contentItem()->setSize(extent);
    window.setColor(Qt::black);
    require(control.initialize() && control.rhi() == rhi, "offscreen Qt did not adopt SwiftShader");
    ReadyLibraryTarget hdr(rhi, extent, true, 0, true), sdr(rhi, extent, true);
    ReadyDisplayHDR convert;
    qputenv("READY_DISPLAY_LIBRARY_SCENE", (path + "/missing/scene.qml").toUtf8());
    require(!convert.prepare(rhi, hdr.color.get()), "missing shader accepted");
    qputenv("READY_DISPLAY_LIBRARY_SCENE", (path + "/scene.qml").toUtf8());
    require(!convert.prepare(rhi, hdr.color.get(), 8, true, 3), "HDR allowed on XR24");
    require(convert.prepare(rhi, hdr.color.get()), "HDR compute pipeline rejected");
    require(!convert.configure(10, true, 2, true) && !convert.configure(10, true, 1, false)
            && !convert.configure(8, true, 3, true) && !convert.configure(12, false, 1, true)
            && !convert.configure(8, false, 0, true) && !convert.configure(10, false, 4, false),
            "invalid output configuration accepted");

    // The packed XR30 buffer is copied to an image and read back as raw
    // words. No sampling or channel swizzle is performed on that image.
    std::unique_ptr<QRhiTexture> sink(rhi->newTexture(QRhiTexture::RGB10A2, extent, 1, QRhiTexture::UsedAsTransferSource));
    std::unique_ptr<QRhiTexture> input(rhi->newTexture(QRhiTexture::RGB10A2, extent));
    std::unique_ptr<QRhiTexture> sink8(rhi->newTexture(QRhiTexture::BGRA8, extent, 1, QRhiTexture::UsedAsTransferSource));
    std::unique_ptr<QRhiTexture> wide(rhi->newTexture(QRhiTexture::RGB10A2, extent));
    require(input->create() && sink->create() && sink8->create() && wide->create(), "missing test textures");
    renderer.picture = input.get();

    // Four grays, then saturated and mixed BT.2020 colors. Both negative
    // and >1 extended-sRGB channels are needed to reproduce these colors.
    const std::array<std::array<int,3>,8> colors = {{{0,0,0}, {80,80,80}, {203,203,203}, {1000,1000,1000},
        {800,40,40}, {20,600,20}, {20,20,900}, {650,85,320}}};
    std::array<uint32_t, width * height> source{};
    for (size_t i = 0; i < source.size(); ++i) {
        auto [r,g,b] = colors[(i % width) / 8];
        source[i] = 0xc0000000U | pq(r) | (pq(g)<<10) | (pq(b)<<20); // AB30
    }
    QRhiCommandBuffer *commands = nullptr;
    require(rhi->beginOffscreenFrame(&commands) == QRhi::FrameOpSuccess, "begin test upload");
    auto *upload = rhi->nextResourceUpdateBatch();
    QRhiTextureSubresourceUploadDescription entry(source.data(), sizeof(source));
    entry.setSourceSize(extent);
    upload->uploadTexture(input.get(), QRhiTextureUploadDescription({QRhiTextureUploadEntry(0,0,entry)}));
    std::array<uint32_t, width * height> wideSource{};
    for (size_t i = 0; i < wideSource.size(); ++i) {
        auto [r,g,b] = wideColors[(i % width) / 8];
        wideSource[i] = 0xc0000000U | r | (g<<10) | (b<<20); // AB3S
    }
    QRhiTextureSubresourceUploadDescription entrySDR(wideSource.data(), sizeof(wideSource));
    entrySDR.setSourceSize(extent);
    upload->uploadTexture(wide.get(), QRhiTextureUploadDescription({QRhiTextureUploadEntry(0,0,entrySDR)}));
    commands->resourceUpdate(upload);
    require(rhi->endOffscreenFrame() == QRhi::FrameOpSuccess, "upload page");
    const auto barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(vk.getInstanceProcAddr("vkCmdPipelineBarrier"));
    const auto copy = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(vk.getInstanceProcAddr("vkCmdCopyBufferToImage"));
    require(barrier && copy, "missing SwiftShader commands");

    auto frame = [&](bool extended, int depth = 10) {
        auto *output = depth == 10 ? sink.get() : sink8.get();
        renderer.extended = extended && !renderer.wide;
        QCoreApplication::processEvents();
        window.setRenderTarget(QQuickRenderTarget::fromRhiRenderTarget(extended ? hdr.target.get() : sdr.target.get()));
        control.polishItems();
        control.beginFrame();
        control.sync();
        control.render();
        auto *cmd = control.commandBuffer();
        if (extended) {
            auto image = reinterpret_cast<VkImage>(output->nativeTexture().object);
            convert.record(*cmd, image, width, height, barrier, copy);
            output->setNativeLayout(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        }
        QRhiReadbackResult result, scene;
        auto *read = rhi->nextResourceUpdateBatch();
        read->readBackTexture(QRhiReadbackDescription(extended ? output : sdr.color.get()), &result);
        if (extended) read->readBackTexture(QRhiReadbackDescription(hdr.color.get()), &scene);
        cmd->resourceUpdate(read);
        control.endFrame();
        require(rhi->finish() == QRhi::FrameOpSuccess && result.pixelSize == extent, "readback failed");
        if (extended) {
            require(scene.data.size() == width * height * 8, "RGBA16F readback size");
            auto channel = [&](int x, int component) {
                qfloat16 value;
                std::memcpy(&value, scene.data.constData() + 8*x + 2*component, sizeof(value));
                return float(value);
            };
            if (renderer.wide) {
                for (int i = 0; i < 4; ++i)
                    require(std::abs(channel(i*8+4,0) - wideColors[i][0]/1023.f) < 0.001f, "AB3S gray altered");
            } else
                require(std::abs(channel(20, 0) - 1.f) < 0.01f, "wrong diffuse white");
            require(channel(36, 0) > 1.f && channel(36, 1) < 0.f, "scene clipped signed wide gamut");
        }
        return result.data;
    };

    char name[32];
    std::snprintf(name, sizeof(name), "/rw-%08x%08x%08x", arc4random(), arc4random(), arc4random());
    std::unique_ptr<ReadyWebWriter, decltype(&ReadyWebFrameClose)> writer(ReadyWebFrameCreate(name,width,height), ReadyWebFrameClose);
    require(bool(writer), "create private page");
    QVariantMap model{{"surface", QByteArray(name)}, {"width", width}, {"height", height}};
    unsigned failures = 0;
    auto unreadable = [&](const QByteArray&) { ++failures; };
    ReadyWebSurface web(window.contentItem(), renderer, unreadable, path);
    web.setSource(model);
    ReadyWebFramePublishImage(writer.get(), 1, 1);
    auto packed = frame(true);
    for (unsigned i = 0; i < colors.size(); ++i) {
        auto value = pixel(packed, i*8+4);
        require((value >> 30) == 3, "XR30 padding");
        std::printf("XR30 %u %u %u\n", (value >> 20) & 1023, (value >> 10) & 1023, value & 1023);
        for (unsigned j = 0; j < 3; ++j) {
            int channel = (value >> (20 - 10*j)) & 1023;
            require(std::abs(channel - int(pq(colors[i][j]))) <= 4, "XR30 color mismatch");
        }
    }
    require(convert.configure(10, true, 3, true, true), "XB30 rejected");
    web.update();
    auto xb30 = frame(true);
    for (unsigned x = 0; x < width; ++x) {
        uint32_t xr = pixel(packed, x);
        require(pixel(xb30, x) == ((xr & 0xc00ffc00u) | ((xr & 1023u) << 20) | ((xr >> 20) & 1023u)),
                "XB30 swapped or corrupted component");
    }
    std::puts("XB30 and AB30 red-low output verified");
    require(convert.configure(10, true, 3, true), "XR30 restore");
    web.update();
    auto mapped = frame(false);
    require((pixel(mapped, 28) & 0x00ffffff) == 0x00ffffff && !(pixel(mapped, 4) & 0x00ffffff), "SDR tone mapping");
    require(!renderer.releases && !failures, "lost active HDR page");
    renderer.wide = true;
    renderer.picture = wide.get();
    ReadyWebFramePublishImage(writer.get(), 1, 2);
    web.update();
    checkWide(frame(false), 8, 1, false); // Direct SDR QSG target, without compute.
    for (int depth : {8, 10}) {
        for (int space : {1, 2, 3}) {
            for (bool dither : {false, true}) {
                require(convert.configure(depth, false, space, dither), "SDR configuration refused");
                web.update();
                auto result = frame(true, depth);
                checkWide(result, depth, space, dither);
                if (dither) {
                    web.update();
                    require(result == frame(true, depth), "dither changed on static frame");
                }
            }
        }
    }
    renderer.wide = false;
    renderer.picture = input.get();
    ReadyWebFramePublishImage(writer.get(), 1, 3);
    require(convert.configure(10, true, 3, true), "failed to restore PQ");
    web.update();
    require(frame(true) == packed && !renderer.releases && !failures, "SDR to PQ on same stream");
    source.fill(0xff23589a);
    require(ReadyWebFramePublish(writer.get(), source.data(), width*4, sizeof(source)), "publish SDR");
    web.update();
    require(pixel(frame(false), 12) == source[0] && renderer.releases == 1, "SDR handoff");
    ReadyWebFramePublishImage(writer.get(), 1, 4);
    web.update();
    require(frame(true) == packed && !failures, "return to HDR");
    web.setSource({});
    frame(false);
    require(renderer.releases == 2, "leaked page lease");
    renderer.picture = nullptr;
    web.setSource(model);
    frame(false);
    web.update();
    frame(false);
    require(failures == 1, "page refusal should be reported once per surface");
    window.setRenderTarget({});
    control.invalidate();
}

} // namespace

int main(int argc, char** argv)
{
    require(argc == 3 && qEnvironmentVariable("QT_QPA_PLATFORM") == "offscreen"
            && qEnvironmentVariable("QSG_RHI_BACKEND") == "vulkan", "use test_web_hdr.py");
    QFileInfo driver(QString::fromUtf8(argv[1]));
    require(driver.fileName() == "libvk_swiftshader.dylib" && driver.isAbsolute() && driver.isFile(), "SwiftShader required");
    auto* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    require(lib, "load SwiftShader");
    auto resolve = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
    auto negotiate = reinterpret_cast<VkResult (*)(uint32_t*)>(dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    uint32_t version = 5;
    require(resolve && negotiate && negotiate(&version) == VK_SUCCESS && version >= 3, "missing SwiftShader resolver");
    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    QVulkanInstance vk;
    QVulkanInstancePrivate::get(&vk)->platformInst.reset(new SoftwareInstance(resolve));
    vk.setFlags(QVulkanInstance::NoDebugOutputRedirect | QVulkanInstance::NoPortabilityDrivers);
    vk.setApiVersion(QVersionNumber(1,3));
    require(vk.create(), "initialize software Vulkan");
    QRhiVulkanInitParams params;
    params.inst = &vk;
    std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::Vulkan, &params));
    require(rhi && rhi->driverInfo().deviceName.contains("SwiftShader"), "unexpected backend");
    exercise(vk, rhi.get(), QString::fromUtf8(argv[2]));
    std::puts("Qt SwiftShader: XR24/XR30, AB3S, PQ, sRGB, P3, BT.2020, dithering, stream changes and rejection passed");
}
