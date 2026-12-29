#pragma once

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>

std::optional<nlohmann::json> toml_parse(std::string_view input, std::string* error = nullptr);
