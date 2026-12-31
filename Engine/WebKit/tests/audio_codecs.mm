// SPDX-License-Identifier: GPL-3.0-only
// xcrun clang++ -std=c++20 -fobjc-arc audio_codecs.mm -framework AudioToolbox -framework AppKit -framework WebKit -o "$TMPDIR/audio-codecs"
// Run once without arguments, then with --webkit under the same framework paths as Ready.
#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <WebKit/WebKit.h>
#include <algorithm>
#include <cstdio>
#include <vector>

static void check(bool result, const char* message)
{
    if (!result) {
        fprintf(stderr, "%s\n", message);
        exit(1);
    }
}

static std::vector<AudioFormatID> formats(AudioFormatPropertyID property)
{
    UInt32 size = 0;
    check(!AudioFormatGetPropertyInfo(property, 0, nullptr, &size) && size && !(size % sizeof(AudioFormatID)), "Invalid audio registry size");
    std::vector<AudioFormatID> ids(size / sizeof(AudioFormatID));
    check(!AudioFormatGetProperty(property, 0, nullptr, &size, ids.data()) && size == ids.size() * sizeof(AudioFormatID), "Invalid audio registry");
    return ids;
}

static bool canEncode(AudioFormatID codec, UInt32 rate, UInt32 channels)
{
    AudioStreamBasicDescription pcm { }, encoded { };
    FillOutASBDForLPCM(pcm, rate, channels, 32, 32, true, false);
    encoded.mSampleRate = rate;
    encoded.mChannelsPerFrame = channels;
    encoded.mFormatID = codec;
    UInt32 size = sizeof(encoded);
    if (AudioFormatGetProperty(kAudioFormatProperty_FormatInfo, 0, nullptr, &size, &encoded)
        || encoded.mFormatID != codec || encoded.mSampleRate != rate || encoded.mChannelsPerFrame != channels)
        return false;
    AudioConverterRef converter = nullptr;
    if (AudioConverterNew(&pcm, &encoded, &converter))
        return false;
    UInt32 packetSize = 0;
    size = sizeof(packetSize);
    bool usable = !AudioConverterGetProperty(converter, kAudioConverterPropertyMaximumOutputPacketSize, &size, &packetSize) && packetSize;
    AudioConverterDispose(converter);
    return usable;
}

static int run(bool webkit)
{
    auto decoders = formats(kAudioFormatProperty_DecodeFormatIDs);
    auto encoders = formats(kAudioFormatProperty_EncodeFormatIDs);
    printf("AudioToolbox lists %zu decoder IDs and %zu encoder IDs\n", decoders.size(), encoders.size());
    auto supported = [encoders](AudioFormatID id, UInt32 rate, UInt32 channels) {
        return std::find(encoders.begin(), encoders.end(), id) != encoders.end() && canEncode(id, rate, channels);
    };
    NSMutableDictionary* expected = [NSMutableDictionary dictionary];
    for (auto id : encoders) {
        if (id == kAudioFormatLinearPCM)
            continue; // WebCodecs requires an explicit sample type for PCM.
        NSString* token = [NSString stringWithFormat:@"macos.%08x", id];
        expected[token] = @(supported(id, 48000, 2));
        printf("%s encode 48000 stereo %s\n", token.UTF8String, [expected[token] boolValue] ? "yes" : "no");
    }
    check(supported(kAudioFormatMPEG4AAC, 48000, 2), "Missing AAC encoder");
    check(supported(kAudioFormatAppleLossless, 48000, 2), "Missing ALAC encoder");
    check(!supported(kAudioFormatiLBC, 48000, 2), "Unexpected stereo iLBC encoder");
    check(std::find(decoders.begin(), decoders.end(), kAudioFormatMPEGLayer3) != decoders.end(), "Missing MP3 decoder");
    expected[@"alac"] = @YES;
    expected[@"mp3"] = @(supported(kAudioFormatMPEGLayer3, 48000, 2));
    expected[@"flac"] = @(supported(kAudioFormatFLAC, 48000, 2));
    if (!webkit)
        return 0;

    [NSApplication sharedApplication];
    WKWebViewConfiguration* config = [WKWebViewConfiguration new];
    config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
    WKWebView* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 500, 300) configuration:config];
    NSDate* end = [NSDate dateWithTimeIntervalSinceNow:20];
    [view loadHTMLString:@"<!doctype html><title>Ready</title>" baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
    while ((view.loading || ![view.title isEqualToString:@"Ready"]) && end.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    NSString* script = @R"JS(
        const cfg = codec => ({codec, sampleRate:48000, numberOfChannels:2});
        const failures = [];
        for (const [codec, supported] of Object.entries(expected)) {
            const answer = await AudioEncoder.isConfigSupported(cfg(codec));
            if (answer.supported !== supported) failures.push('encode ' + codec);
        }
        for (const codec of ['mp4a.40.2junk', 'macos.6zzzzzzz', 'macos.616c6163x', 'macos.00000000', 'macos.6c70636d', 'pcm--u8']) {
            for (const type of [AudioEncoder, AudioDecoder])
                if ((await type.isConfigSupported(cfg(codec))).supported) failures.push(type.name + ' ' + codec);
        }
        for (const codec of ['mp3', 'macos.2e6d7033', 'mp4a.6B', 'pcm-f32'])
            if (!(await AudioDecoder.isConfigSupported(cfg(codec))).supported) failures.push('decode ' + codec);
        for (const codec of ['alac', 'flac'])
            if ((await AudioDecoder.isConfigSupported(cfg(codec))).supported) failures.push('missing description ' + codec);
        return failures;
    )JS";
    __block bool done = false;
    [view callAsyncJavaScript:script arguments:@{@"expected":expected} inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(id failures, NSError* error) {
        if (error || [failures count])
            NSLog(@"WebCodecs errors %@ %@", error, failures);
        check(!error && [failures isKindOfClass:NSArray.class] && ![failures count], "Unexpected WebCodecs result");
        done = true;
    }];
    while (!done && end.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    check(done, "WebCodecs timeout");
    return 0;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        check(argc == 1 || (argc == 2 && !strcmp(argv[1], "--webkit")), "usage: audio-codecs [--webkit]");
        return run(argc == 2);
    }
}
