#pragma once

#include "core/types.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct ModelMatch {
  Model model;
  std::optional<ThinkingLevel> thinking;
};

struct ProviderExtra {
  std::optional<std::string> api_key;
  std::map<std::string, std::string> headers;
};

struct VirtualModelRoute {
  std::string provider;
  std::string model_id;
  std::optional<ThinkingLevel> thinking;
};

struct VirtualModelDefinition {
  std::string id;
  std::string name;
  std::string provider = "pi-virtual";
  std::map<std::string, VirtualModelRoute> routes;
};

struct ModelCatalog {
  std::filesystem::path agent_dir;
  std::vector<Model> models;
  std::map<std::string, ProviderExtra> provider_extras;
  std::vector<std::string> scoped_patterns;
  std::map<std::string, VirtualModelDefinition> virtual_models;
};

ModelCatalog models_load(const std::filesystem::path& agent_dir);
std::vector<Model> models_find(const ModelCatalog& cat, const std::string& filter = "");
std::optional<Model> models_get(const ModelCatalog& cat, const std::string& provider, const std::string& id);
std::optional<ModelMatch> models_resolve_pattern(const ModelCatalog& cat, const std::string& raw);
Model models_default(const ModelCatalog& cat);
std::optional<std::string> models_provider_api_key(const ModelCatalog& cat, const std::string& provider);
ModelCatalog models_set_scoped(ModelCatalog cat, std::vector<std::string> patterns);
std::vector<ModelMatch> models_resolved_scoped(const ModelCatalog& cat);
ModelCatalog models_set_acp_models(ModelCatalog cat, const std::vector<Model>& acp_models);

ModelCatalog models_register_virtual(ModelCatalog cat, VirtualModelDefinition def);
std::optional<VirtualModelRoute> models_resolve_virtual_route(const ModelCatalog& cat, const std::string& provider,
                                                              const std::string& model_id,
                                                              const std::string& request_kind);

std::vector<ThinkingLevel> available_thinking_levels(const Model& m);
ThinkingLevel clamp_thinking_level(const Model& m, ThinkingLevel lvl);
ThinkingLevel next_thinking_level(const Model& m, ThinkingLevel current);
