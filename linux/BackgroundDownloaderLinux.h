#pragma once
#include <ReactCommon/TurboModule.h>

namespace layla {
std::shared_ptr<facebook::react::TurboModule> makeBackgroundDownloaderModule(
    const std::shared_ptr<facebook::react::CallInvoker>& invoker);
}
