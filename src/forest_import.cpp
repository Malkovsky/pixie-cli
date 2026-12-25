#include "forest_import.h"

#include <pixie/decision_tree/import/catboost.h>
#include <pixie/decision_tree/import/lightgbm.h>
#include <pixie/decision_tree/import/xgboost.h>
#include <pixie/io/mapped_file.h>
#include <pixie/serialization.h>
#include <simdjson.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pixie_cli {
namespace {
using namespace pixie::decision_tree;
using Json = simdjson::dom::element;
using Fields = std::map<std::string, std::string>;

template <class T>
T Number(std::string_view token, std::string_view name) {
  T value;
  auto [end, error] =
      std::from_chars(token.data(), token.data() + token.size(), value);
  if (error != std::errc{} || end != token.data() + token.size()) {
    throw std::invalid_argument("invalid " + std::string(name));
  }
  return value;
}

template <class T>
std::vector<T> Tokens(const Fields& fields, const std::string& key) {
  std::vector<T> result;
  auto it = fields.find(key);
  if (it == fields.end()) {
    return result;
  }
  std::istringstream stream(it->second);
  std::string token;
  while (stream >> token) {
    if constexpr (std::is_same_v<T, std::string>) {
      result.push_back(token);
    } else {
      result.push_back(Number<T>(token, key));
    }
  }
  return result;
}

std::uint32_t Count(const Fields& fields, const std::string& name) {
  if (!fields.contains(name)) {
    throw std::invalid_argument("missing " + name);
  }
  return Number<std::uint32_t>(fields.at(name), name);
}

void AppendLightTree(LightGBMModel& model, const Fields& fields) {
  try {
    if (Count(fields, "Tree") != model.trees.size()) {
      throw std::invalid_argument("out-of-order Tree index");
    }
    auto& tree = model.trees.emplace_back();
    tree.is_linear =
        (fields.contains("is_linear") && Count(fields, "is_linear") != 0) ||
        fields.contains("leaf_coeff") || fields.contains("leaf_features");
    tree.split_feature = Tokens<std::int32_t>(fields, "split_feature");
    tree.decision_type = Tokens<std::int32_t>(fields, "decision_type");
    tree.left_child = Tokens<std::int32_t>(fields, "left_child");
    tree.right_child = Tokens<std::int32_t>(fields, "right_child");
    tree.threshold = Tokens<double>(fields, "threshold");
    tree.leaf_value = Tokens<double>(fields, "leaf_value");
    tree.cat_boundaries = Tokens<std::uint32_t>(fields, "cat_boundaries");
    tree.cat_threshold = Tokens<std::uint32_t>(fields, "cat_threshold");
    if (Count(fields, "num_leaves") != tree.leaf_value.size() ||
        tree.leaf_value.size() != tree.split_feature.size() + 1) {
      throw std::invalid_argument("inconsistent num_leaves");
    }
    const auto cats = Count(fields, "num_cat");
    if (tree.cat_boundaries.size() != (cats ? std::size_t(cats) + 1 : 0)) {
      throw std::invalid_argument("inconsistent num_cat");
    }
  } catch (const std::invalid_argument& e) {
    throw std::invalid_argument("tree " + fields.at("Tree") + ": " + e.what());
  }
}

LightGBMModel ReadLightGBM(const std::string& path) {
  std::ifstream input(path);
  if (!input) {
    throw std::invalid_argument("cannot open model file");
  }
  LightGBMModel model;
  Fields header, tree;
  std::string line;
  bool ended = false;
  while (std::getline(input, line)) {
    if (line.ends_with('\r')) {
      line.pop_back();
    }
    if (line.empty() || line == "tree") {
      continue;
    }
    constexpr std::string_view prefix = "pandas_categorical:";
    if (line.starts_with(prefix)) {
      simdjson::dom::parser parser;
      auto categories =
          parser.parse(line.data() + prefix.size(), line.size() - prefix.size())
              .value();
      model.extra =
          "{\"pandas_categorical\":" + simdjson::to_string(categories) + "}";
      continue;
    }
    if (ended) {
      if (line.starts_with("Tree=")) {
        throw std::invalid_argument("tree after end of trees");
      }
      continue;
    }
    if (line == "end of trees" || line.starts_with("Tree=")) {
      if (!tree.empty()) {
        AppendLightTree(model, tree);
      }
      tree.clear();
      if (line == "end of trees") {
        ended = true;
        continue;
      }
    }
    if (line == "average_output") {
      model.average_output = true;
      continue;
    }
    auto pos = line.find('=');
    if (pos == line.npos) {
      throw std::invalid_argument("expected key=value");
    }
    const auto key = line.substr(0, pos);
    auto& section = tree.empty() && key != "Tree" ? header : tree;
    if (!section.emplace(key, line.substr(pos + 1)).second) {
      throw std::invalid_argument("duplicate " + key);
    }
  }
  if (input.bad()) {
    throw std::invalid_argument("failed to read model");
  }
  if (!tree.empty()) {
    AppendLightTree(model, tree);
  }
  if (header.contains("version") && header.at("version") != "v4" &&
      header.at("version") != "v3") {
    throw std::invalid_argument("unsupported version");
  }
  auto maximum = Count(header, "max_feature_idx");
  if (maximum == UINT32_MAX) {
    throw std::invalid_argument("max_feature_idx overflow");
  }
  model.num_feature = maximum + 1;
  model.num_class = Count(header, "num_class");
  model.num_tree_per_iteration = Count(header, "num_tree_per_iteration");
  model.feature_names = Tokens<std::string>(header, "feature_names");
  model.objective = header["objective"];
  if (header.contains("tree_sizes") &&
      Tokens<std::size_t>(header, "tree_sizes").size() != model.trees.size()) {
    throw std::invalid_argument("inconsistent tree_sizes");
  }
  return model;
}

// DOM lookup would otherwise silently select the first of conflicting fields.
void CheckUniqueKeys(Json value) {
  if (value.is_array()) {
    for (auto child : value.get_array()) {
      CheckUniqueKeys(child);
    }
  } else if (value.is_object()) {
    std::set<std::string_view> keys;
    for (auto field : value.get_object()) {
      if (!keys.insert(field.key).second) {
        throw std::invalid_argument("duplicate field " +
                                    std::string(field.key));
      }
      CheckUniqueKeys(field.value);
    }
  }
}

bool Has(Json object, std::string_view name) {
  return object[name].error() != simdjson::NO_SUCH_FIELD;
}

Json Field(Json object, std::string_view name) {
  Json result;
  if (object[name].get(result)) {
    throw std::invalid_argument("missing " + std::string(name));
  }
  return result;
}

std::string Metadata(Json object,
                     std::initializer_list<std::string_view> keys) {
  std::string result;
  for (auto key : keys) {
    if (Has(object, key)) {
      result += result.empty() ? "{\"" : ",\"";
      result += key;
      result += "\":" + simdjson::to_string(Field(object, key));
    }
  }
  if (!result.empty()) {
    result += '}';
  }
  return result;
}

template <class T>
T Scalar(Json value, std::string_view name) {
  if constexpr (std::is_same_v<T, std::string>) {
    if (value.is_string()) {
      return std::string(value.get_string().value());
    }
  } else if constexpr (std::is_floating_point_v<T>) {
    double real;
    if (!value.get_double().get(real) &&
        std::abs(real) <= std::numeric_limits<T>::max()) {
      return static_cast<T>(real);
    }
  } else {
    std::int64_t integer;
    if (!value.get_int64().get(integer) && std::in_range<T>(integer)) {
      return static_cast<T>(integer);
    }
  }
  throw std::invalid_argument("invalid " + std::string(name));
}

template <class T>
T Get(Json object, std::string_view name) {
  return Scalar<T>(Field(object, name), name);
}

std::uint32_t Param(Json object, std::string_view name) {
  auto field = Field(object, name);
  if (field.is_string()) {
    return Number<std::uint32_t>(field.get_string().value(), name);
  }
  return Scalar<std::uint32_t>(field, name);
}

template <class T>
std::vector<T> Array(Json value, std::string_view name) {
  if (!value.is_array()) {
    throw std::invalid_argument("expected array for " + std::string(name));
  }
  std::vector<T> result;
  for (Json item : value.get_array()) {
    if constexpr (std::is_same_v<T, std::int32_t>) {
      if (name == "default_left" && item.is_bool()) {
        result.push_back(item.get_bool().value());
        continue;
      }
    }
    result.push_back(Scalar<T>(item, name));
  }
  return result;
}

template <class T>
std::vector<T> OptionalArray(Json object, std::string_view name) {
  return Has(object, name) ? Array<T>(Field(object, name), name)
                           : std::vector<T>{};
}

std::vector<float> BaseScore(Json value) {
  if (value.is_array()) {
    return Array<float>(value, "base_score");
  }
  if (!value.is_string()) {
    return {Scalar<float>(value, "base_score")};
  }
  const auto text = value.get_string().value();
  if (!text.starts_with('[')) {
    return {Number<float>(text, "base_score")};
  }
  simdjson::dom::parser parser;
  return Array<float>(parser.parse(text.data(), text.size()).value(),
                      "base_score");
}

XGBoostTree ReadXGBoostTree(Json raw, std::size_t index) {
  if (Has(raw, "id") && Param(raw, "id") != index) {
    throw std::invalid_argument("out-of-order id");
  }
  XGBoostTree tree;
  tree.left_children =
      Array<std::int32_t>(Field(raw, "left_children"), "left_children");
  tree.right_children =
      Array<std::int32_t>(Field(raw, "right_children"), "right_children");
  tree.split_indices =
      Array<std::int32_t>(Field(raw, "split_indices"), "split_indices");
  tree.default_left =
      Array<std::int32_t>(Field(raw, "default_left"), "default_left");
  tree.split_type = OptionalArray<std::int32_t>(raw, "split_type");
  tree.categories = OptionalArray<std::int32_t>(raw, "categories");
  tree.categories_nodes = OptionalArray<std::int32_t>(raw, "categories_nodes");
  tree.categories_segments =
      OptionalArray<std::int32_t>(raw, "categories_segments");
  tree.categories_sizes = OptionalArray<std::int32_t>(raw, "categories_sizes");
  tree.split_conditions =
      Array<float>(Field(raw, "split_conditions"), "split_conditions");
  tree.base_weights = OptionalArray<float>(raw, "base_weights");
  if (Has(raw, "tree_param")) {
    const auto params = Field(raw, "tree_param");
    if (Has(params, "num_nodes") &&
        Param(params, "num_nodes") != tree.left_children.size()) {
      throw std::invalid_argument("inconsistent num_nodes");
    }
    if (Has(params, "num_deleted") && Param(params, "num_deleted")) {
      throw std::invalid_argument("unsupported num_deleted");
    }
    if (Has(params, "size_leaf_vector")) {
      tree.size_leaf_vector = Param(params, "size_leaf_vector");
    }
  }
  return tree;
}

XGBoostModel ReadXGBoost(Json root) {
  XGBoostModel model;
  model.version = Array<std::int32_t>(Field(root, "version"), "version");
  const auto learner = Field(root, "learner");
  const auto params = Field(learner, "learner_model_param");
  model.num_feature = Param(params, "num_feature");
  model.num_class = Param(params, "num_class");
  if (Has(params, "num_target")) {
    model.num_target = Param(params, "num_target");
  }
  model.base_score = BaseScore(Field(params, "base_score"));
  model.feature_names = OptionalArray<std::string>(learner, "feature_names");
  model.objective = Get<std::string>(Field(learner, "objective"), "name");
  auto booster = Field(learner, "gradient_booster");
  model.booster = Get<std::string>(booster, "name");
  if (model.booster != "gbtree" && model.booster != "dart") {
    throw std::invalid_argument("unsupported gradient_booster.name");
  }
  model.weight_drop = OptionalArray<float>(booster, "weight_drop");
  if (model.booster == "dart") {
    booster = Field(booster, "gbtree");
    if (Has(booster, "name") && Get<std::string>(booster, "name") != "gbtree") {
      throw std::invalid_argument("unsupported dart.gbtree.name");
    }
  }
  const auto forest = Field(booster, "model");
  const auto info = Field(forest, "gbtree_model_param");
  if (Has(info, "num_parallel_tree")) {
    model.num_parallel_tree = Param(info, "num_parallel_tree");
  }
  model.tree_info =
      Array<std::int32_t>(Field(forest, "tree_info"), "tree_info");
  model.iteration_indptr =
      OptionalArray<std::int32_t>(forest, "iteration_indptr");
  if (Has(forest, "cats")) {
    auto cats = Field(forest, "cats");
    for (auto field : cats.get_object()) {
      if (field.value.get_array().value().size()) {
        model.recoded = true;
      }
    }
  }
  model.extra = Metadata(learner, {"feature_types", "attributes"});
  for (Json tree : Field(forest, "trees").get_array()) {
    try {
      model.trees.push_back(ReadXGBoostTree(tree, model.trees.size()));
    } catch (const std::invalid_argument& e) {
      throw std::invalid_argument("tree " + std::to_string(model.trees.size()) +
                                  ": " + e.what());
    }
  }
  if (Param(info, "num_trees") != model.trees.size()) {
    throw std::invalid_argument("inconsistent num_trees");
  }
  return model;
}

CatBoostSplit ReadSplit(Json raw) {
  CatBoostSplit split;
  split.split_type = Get<std::string>(raw, "split_type");
  if (split.split_type != "FloatFeature") {
    throw std::invalid_argument("unsupported split_type " + split.split_type);
  }
  split.border = Get<float>(raw, "border");
  split.float_feature_index = Get<std::uint32_t>(raw, "float_feature_index");
  return split;
}

std::int32_t ReadNode(Json raw, CatBoostTree& tree) {
  if (tree.nodes.size() > INT32_MAX) {
    throw std::invalid_argument("too many nodes");
  }
  const auto index = static_cast<std::int32_t>(tree.nodes.size());
  tree.nodes.emplace_back();
  if (Has(raw, "value")) {
    if (Has(raw, "left") || Has(raw, "right") || Has(raw, "split")) {
      throw std::invalid_argument("ambiguous leaf value");
    }
    const auto value = Field(raw, "value");
    if (value.is_array()) {
      tree.nodes[index].value = Array<double>(value, "value");
    } else {
      tree.nodes[index].value = {Scalar<double>(value, "value")};
    }
  } else {
    tree.nodes[index].split = ReadSplit(Field(raw, "split"));
    const auto left = ReadNode(Field(raw, "left"), tree);
    const auto right = ReadNode(Field(raw, "right"), tree);
    tree.nodes[index].left = left;
    tree.nodes[index].right = right;
  }
  return index;
}

CatBoostModel ReadCatBoost(Json root) {
  CatBoostModel model;
  const auto info = Field(root, "features_info");
  for (auto key : {"categorical_features", "ctrs", "text_features",
                   "embedding_features"}) {
    if (Has(info, key) && Field(info, key).get_array().value().size()) {
      throw std::invalid_argument(std::string("unsupported ") + key);
    }
  }
  std::map<std::size_t, std::string> names;
  for (Json raw : Field(info, "float_features").get_array()) {
    auto& feature = model.float_features.emplace_back();
    feature.feature_index = Get<std::uint32_t>(raw, "feature_index");
    feature.flat_feature_index = Get<std::uint32_t>(raw, "flat_feature_index");
    if (Has(raw, "nan_value_treatment")) {
      feature.nan_value_treatment =
          Get<std::string>(raw, "nan_value_treatment");
    }
    if (Has(raw, "feature_id")) {
      names[feature.flat_feature_index] = Get<std::string>(raw, "feature_id");
    }
  }
  if (model.float_features.size() > UINT32_MAX) {
    throw std::invalid_argument("too many features");
  }
  model.num_feature = model.float_features.size();
  if (names.size() == model.num_feature &&
      std::ranges::any_of(
          names, [](const auto& item) { return !item.second.empty(); })) {
    for (const auto& [index, name] : names) {
      model.feature_names.push_back(name);
    }
  }
  if (Has(root, "scale_and_bias")) {
    const auto affine = Field(root, "scale_and_bias").get_array().value();
    if (affine.size() != 2) {
      throw std::invalid_argument("invalid scale_and_bias");
    }
    model.scale = Scalar<double>(affine.at(0).value(), "scale");
    model.bias = Array<double>(affine.at(1).value(), "bias");
  }
  if (Has(root, "model_info")) {
    auto metadata = Field(root, "model_info");
    model.extra = Metadata(metadata, {"class_params", "multiclass_params"});
    if (Has(metadata, "params")) {
      auto params = Field(metadata, "params");
      if (params.is_object() && Has(params, "loss_function")) {
        model.objective =
            Get<std::string>(Field(params, "loss_function"), "type");
      }
    }
  }
  const bool symmetric = Has(root, "oblivious_trees");
  if (symmetric == Has(root, "trees")) {
    throw std::invalid_argument("expected exactly one tree representation");
  }
  for (Json raw :
       Field(root, symmetric ? "oblivious_trees" : "trees").get_array()) {
    auto& tree = model.trees.emplace_back();
    try {
      if (symmetric) {
        const auto splits = Field(raw, "splits");
        if (!splits.is_null()) {
          for (Json split : splits.get_array()) {
            tree.splits.push_back(ReadSplit(split));
          }
        }
        tree.leaf_values =
            Array<double>(Field(raw, "leaf_values"), "leaf_values");
      } else {
        ReadNode(raw, tree);
      }
    } catch (const std::invalid_argument& e) {
      throw std::invalid_argument(
          "tree " + std::to_string(model.trees.size() - 1) + ": " + e.what());
    }
  }
  return model;
}
}  // namespace

Model LoadForest(const std::string& path,
                 std::string_view source,
                 Optimization policy,
                 std::optional<bool> fuse) {
  try {
    if (source == "pixie") {
      pixie::io::MappedFile file(path);
      pixie::BinaryReader reader(file.as_bytes());
      auto result = Model::deserialize(reader, policy, fuse);
      if (!reader.empty()) {
        throw std::invalid_argument("trailing archive bytes");
      }
      return result;
    }
    if (source == "lightgbm") {
      return ImportLightGBM(ReadLightGBM(path), fuse.value_or(true), policy);
    }
    simdjson::dom::parser parser;
    const auto root = parser.load(path).value();
    CheckUniqueKeys(root);
    if (source == "xgboost") {
      return ImportXGBoost(ReadXGBoost(root), fuse.value_or(true), policy);
    }
    return ImportCatBoost(ReadCatBoost(root), fuse.value_or(true), policy);
  } catch (const std::exception& e) {
    throw std::invalid_argument(std::string(source) + " model '" + path +
                                "': " + e.what());
  }
}
}  // namespace pixie_cli
