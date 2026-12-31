// SPDX-License-Identifier: GPL-3.0-only
#include <ReadyEpic/ReadyEpic.h>

#include "Dispatch.hpp"

#include <cstdlib>
#include <cstring>

namespace {
constexpr std::size_t maxCredentials = 256 * 1024;
constexpr std::size_t maxOptions = 1024 * 1024;

ready::epic::JSON inputObject(const uint8_t* input, std::size_t size, std::size_t limit) {
    if (!input || size == 0 || size > limit) {
        throw ready::epic::Error("invalid_request", "Invalid ReadyEpic request size");
    }
    auto data = ready::epic::JSON::parse(input, input + size, nullptr, false);
    if (!data.is_object()) {
        throw ready::epic::Error("invalid_request", "Invalid ReadyEpic JSON input");
    }
    return data;
}

int exportJSON(const ready::epic::JSON& object, uint8_t** output, std::size_t* size) {
    const auto text = object.dump();
    auto* buffer = static_cast<uint8_t*>(std::malloc(text.size()));
    if (!buffer) {
        return -1;
    }
    std::memcpy(buffer, text.data(), text.size());
    *output = buffer;
    *size = text.size();
    return 0;
}
}

uint32_t ready_epic_abi_version(void) {
    return READY_EPIC_ABI_VERSION;
}

int ready_epic_execute(const char* operation, const uint8_t* credentials, std::size_t credentialsSize,
                       const uint8_t* options, std::size_t optionsSize,
                       uint8_t** output, std::size_t* outputSize) {
    return ready_epic_execute_controlled(operation, credentials, credentialsSize, options, optionsSize,
        nullptr, 0, nullptr, nullptr, nullptr, output, outputSize);
}

int ready_epic_execute_controlled(const char* operation, const uint8_t* credentials, std::size_t credentialsSize,
                                  const uint8_t* options, std::size_t optionsSize,
                                  const uint8_t* oauthConfig, std::size_t oauthConfigSize,
                                  ready_epic_cancel_callback cancelled, ready_epic_progress_callback progress,
                                  void* context, uint8_t** output, std::size_t* outputSize) {
    if (!output || !outputSize) {
        return -1;
    }
    *output = nullptr;
    *outputSize = 0;
    try {
        try {
            if (!operation || strnlen(operation, 65) > 64) {
                throw ready::epic::Error("invalid_request", "Invalid ReadyEpic operation");
            }
            auto request = inputObject(options, optionsSize, maxOptions);
            auto account = credentials == nullptr && credentialsSize == 0 ? ready::epic::JSON() :
                inputObject(credentials, credentialsSize, maxCredentials);
            auto configuration = oauthConfig == nullptr && oauthConfigSize == 0 ? ready::epic::JSON() :
                inputObject(oauthConfig, oauthConfigSize, maxCredentials);
            ready::epic::Cancelled isCancelled;
            ready::epic::Progress reportProgress;
            if (cancelled) {
                isCancelled = [=] { return cancelled(context) != 0; };
            }
            if (progress) {
                reportProgress = [=](auto written, auto total, auto network) {
                    progress(context, written, total, network);
                };
            }
            return exportJSON(ready::epic::dispatch(operation, std::move(account), request,
                ready::epic::systemHTTPS, configuration, std::move(isCancelled), std::move(reportProgress)),
                output, outputSize);
        } catch (const ready::epic::Error& error) {
            return exportJSON({
                {"type", "error"}, {"code", error.code}, {"message", error.what()},
                {"status", error.status}
            }, output, outputSize);
        } catch (...) {
            return exportJSON({
                {"type", "error"}, {"code", "internal_error"}, {"message", "The Epic operation failed"}
            }, output, outputSize);
        }
    } catch (...) {
        return -1;
    }
}

void ready_epic_free(uint8_t* output, std::size_t outputSize) {
    if (output) {
        volatile auto* bytes = output;
        for (std::size_t offset = 0; offset < outputSize; ++offset) {
            bytes[offset] = 0;
        }
        std::free(output);
    }
}
