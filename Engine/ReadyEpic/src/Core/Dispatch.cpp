// SPDX-License-Identifier: GPL-3.0-only
#include "Dispatch.hpp"

#include "Cloud/EpicCloud.hpp"
#include "Content/EpicContent.hpp"
#include "Content/EpicPayload.hpp"
#include "Social/EpicSocial.hpp"
#include "Store.hpp"
#include "OAuth.hpp"

namespace ready::epic {
JSON dispatch(std::string_view operation, JSON credentials, const JSON& options, Transport transport,
              const JSON& configuration, Cancelled cancelled, Progress progress) {
    if (!options.is_object()) {
        throw Error("invalid_request", "ReadyEpic options must be a JSON object");
    }
    if (isOAuthOperation(operation)) {
        auto result = runOAuth(operation, configuration, credentials, options, std::move(transport),
                               std::move(cancelled));
        result["type"] = "result";
        return result;
    }
    const bool cloud = isCloudOperation(operation);
    const bool payload = isPayloadOperation(operation);
    const bool content = isContentOperation(operation);
    const bool social = isSocialOperation(operation);
    if (!cloud && !payload && !content && !social && operation != "library" && operation != "launch_info" &&
        operation != "epic_verify_session") {
        throw Error("unsupported_operation", "Unknown ReadyEpic operation");
    }

    Session session(std::move(credentials), std::move(transport), std::move(cancelled), std::move(progress));
    JSON result;
    if (operation == "library") {
        result = library(session);
    } else if (operation == "launch_info") {
        result = launchInfo(session, options);
    } else {
        const auto identity = session.verify();
        if (cloud) {
            result = runCloud(session, operation, options);
        } else if (payload) {
            result = runPayload(session, operation, options);
        } else if (content) {
            result = runContent(session, operation, options);
        } else if (social) {
            result = runSocial(session, operation, options);
        } else {
            result = identity;
        }
    }
    if (!result.is_object()) {
        throw Error("invalid_response", "Invalid ReadyEpic operation result");
    }
    if (!result.contains("type")) {
        result["type"] = "result";
    }
    return result;
}
}
