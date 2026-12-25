#pragma once

#include <pixie/decision_tree/model.h>

#include <optional>
#include <string>
#include <string_view>

namespace pixie_cli {
pixie::decision_tree::Model LoadForest(
    const std::string& path,
    std::string_view source,
    pixie::decision_tree::Optimization policy,
    std::optional<bool> fuse);
}  // namespace pixie_cli
