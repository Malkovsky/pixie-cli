#include "tree_commands.h"

#include <pixie/adapters/tree_display.h>
#include <pixie/io/artifact_file.h>
#include <pixie/io/staged_artifact.h>
#include <simdjson.h>

#include <map>
#include <sstream>

#include "terminal_color.h"

namespace pixie_cli {
namespace {
namespace fs = std::filesystem;
using pixie::adapters::RuntimeTree;
using pixie::io::ArtifactFile;
using pixie::tree::OrderedAdjacency;
ArtifactFile OpenArtifact(const std::string& path, const std::string& mode) {
  try {
    return ArtifactFile(path, mode);
  } catch (const std::system_error& e) {
    throw std::invalid_argument(e.what());
  }
}
using Element = simdjson::dom::element;
using Fields = std::map<std::string, Element, std::less<>>;
Fields fields(Element value) {
  Fields result;
  const auto object = value.get_object().value();
  for (auto [key, item] : object) {
    if (!result.emplace(key, item).second) {
      throw std::invalid_argument("duplicate field: " + std::string(key));
    }
  }
  return result;
}
size_t ordinal(Element item) {
  auto id = item.get_uint64().value();
  if (id > SIZE_MAX) {
    throw std::out_of_range("ID exceeds size_t");
  }
  return id;
}
std::vector<size_t> numbers(Element array) {
  std::vector<size_t> result;
  const auto values = array.get_array().value();
  for (auto child : values) {
    result.push_back(ordinal(child));
  }
  return result;
}
OrderedAdjacency parse_tree(std::istream& in) {
  std::ostringstream buffer;
  buffer << in.rdbuf();
  simdjson::dom::parser parser;
  auto object = fields(parser.parse(buffer.str()).value());
  if (object.size() != 1) {
    throw std::invalid_argument(
        "expected exactly one of children, parents, edges");
  }
  auto& [name, value] = *object.begin();
  if (name == "parents") {
    return OrderedAdjacency::from_parents(numbers(value));
  }
  if (name == "children") {
    OrderedAdjacency::Rows rows;
    const auto array = value.get_array().value();
    for (auto row : array) {
      rows.push_back(numbers(row));
    }
    return OrderedAdjacency(std::move(rows));
  }
  if (name == "edges") {
    std::vector<std::pair<size_t, size_t>> edges;
    const auto array = value.get_array().value();
    for (auto edge : array) {
      auto pair = numbers(edge);
      if (pair.size() != 2) {
        throw std::invalid_argument("edge must contain two IDs");
      }
      edges.emplace_back(pair[0], pair[1]);
    }
    return OrderedAdjacency::from_edges(edges);
  }
  throw std::invalid_argument("unknown tree field: " + name);
}
std::string answer(pixie::adapters::RuntimeTraversalContext& tree,
                   Element doc) {
  auto args = fields(doc);
  auto take = [&](std::string name) {
    auto item = args.extract(name);
    if (item.empty()) {
      throw std::invalid_argument("missing query field: " + name);
    }
    return item.mapped();
  };
  std::ostringstream out;
  out << "{";
  if (args.contains("id")) {
    auto id = take("id");
    if (!id.is_string() && !id.is_int64() && !id.is_uint64()) {
      throw std::invalid_argument("id must be an integer or string");
    }
    out << "\"id\":" << simdjson::minify(id) << ",";
  }
  auto op = take("op").get_string().value();
  auto node = [&](const char* field) { return ordinal(take(field)); };
  auto optional = [&](auto n) {
    if (n) {
      out << *n;
    } else {
      out << "null";
    }
  };
  auto array = [&](auto ids) {
    out << "[";
    bool comma = false;
    for (auto n : ids) {
      if (comma) {
        out << ",";
      }
      out << n;
      comma = true;
    }
    out << "]";
  };
  out << "\"result\":";
  if (op == "size") {
    out << tree.size();
  } else if (op == "root") {
    optional(tree.root());
  } else if (op == "parent") {
    optional(tree.parent(node("node")));
  } else if (op == "degree") {
    out << tree.degree(node("node"));
  } else if (op == "children") {
    array(tree.children(node("node")));
  } else if (op == "child") {
    out << tree.child(node("node"), ordinal(take("index")));
  } else if (op == "path") {
    array(tree.path(node("from"), node("to")));
  } else {
    throw std::invalid_argument("unknown tree operation");
  }
  if (!args.empty()) {
    throw std::invalid_argument("unexpected query field: " +
                                args.begin()->first);
  }
  return out.str() + "}";
}
}  // namespace
TreeCommands::TreeCommands(CLI::App& app) {
  group = app.add_subcommand("tree", "Ordered succinct trees");
  group->require_subcommand(1, 1);
  convert = group->add_subcommand("convert",
                                  "Convert ordered JSON or a tree artifact");
  query = group->add_subcommand("query", "Answer a stream of JSONL queries");
  inspect = group->add_subcommand("inspect",
                                  "Inspect a tree or permutation artifact");
  group->footer(
      "See 'pixie tree convert --help' for tree JSON examples and "
      "'pixie tree query --help' for JSONL queries.");
  convert->footer(
      R"(Choose one JSON form. Each example describes root 3 with children 0 and 1, and node 0 with child 2.
  {"children":[[2],[],[],[0,1]]}
  {"parents":[3,3,0]}
  {"edges":[[3,0],[3,1],[0,2]]}

Example (writes nodes.px and nodes.perm.px):
  echo '{"parents":[3,3,0]}' | pixie tree convert - --to bp -o nodes.px)");
  query->footer(
      R"(Use nodes.perm.px from the convert example to query by the original node IDs.
Send one JSON object per line:
  pixie tree query nodes.px --permutation nodes.perm.px <<'EOF'
{"op":"root"}
{"op":"path","from":2,"to":1}
EOF

Output:
  {"result":3}
  {"result":[2,0,3,1]})");
  print = group->add_subcommand("print", "Print a top-down tree diagram");
  draw = group->add_subcommand("draw", "Write Graphviz DOT to stdout");
  for (auto cmd : {convert, query, print, draw}) {
    cmd->add_option(
           "--cache-size", cache_size,
           "Retained traversal cache (bytes, KB, KiB, MiB; 0 disables)")
        ->transform(CLI::AsSizeValue(true));
  }
  for (auto cmd : {print, draw}) {
    cmd->add_option("--root", root, "Start at this node ID");
    cmd->add_option("--max-nodes", max_nodes, "Maximum displayed nodes")
        ->check(CLI::PositiveNumber)
        ->capture_default_str();
    cmd->add_option("--permutation", perm, "Use source numbering");
  }
  for (auto cmd : {convert, query, inspect, print, draw}) {
    cmd->add_option("input", source, "Input path")->required();
    cmd->add_option("--load-mode", mode, "Binary artifact loading")
        ->check(CLI::IsMember({"ram", "mmap"}))
        ->capture_default_str();
  }
  convert->add_option("--to", encoding, "Output encoding")
      ->check(CLI::IsMember({"bp", "dfuds", "louds", "fc"}))
      ->required();
  convert->add_option("-o,--output", dest, "Tree artifact")->required();
  convert->add_option("--permutation-out", sidecar,
                      "Output mapping (default: NAME.perm.px)");
  convert->add_option("--source-permutation", perm,
                      "Compose with this source mapping");
  query->add_option("--permutation", perm, "Use source numbering");
  query->add_option("--queries", queries, "JSONL path or - for stdin")
      ->capture_default_str();
}
void TreeCommands::run(std::istream& input,
                       std::ostream& output,
                       bool color) const {
  std::shared_ptr<pixie::StaticPermutation> mapping;
  if (!perm.empty()) {
    mapping = std::make_shared<pixie::StaticPermutation>(
        OpenArtifact(perm, mode).permutation());
  }
  auto ids = mapping.get();
  if (*convert) {
    std::ifstream file;
    std::istream* in = &input;
    if (source != "-") {
      file.open(source, std::ios::binary);
      if (!file) {
        throw std::invalid_argument("cannot open " + source);
      }
      in = &file;
    }
    bool json = source == "-" || (in->peek() != 'P');
    auto [tree, p] =
        json ? RuntimeTree::build(parse_tree(*in), encoding, ids, cache_size)
             : OpenArtifact(source, mode)
                   .tree()
                   .with_permutation(mapping)
                   .convert(encoding, cache_size);
    auto ppath = sidecar.empty() ? fs::path(dest).replace_extension(".perm.px")
                                 : fs::path(sidecar);
    if (fs::weakly_canonical(dest) == fs::weakly_canonical(ppath) ||
        (fs::exists(dest) && fs::exists(ppath) &&
         fs::equivalent(dest, ppath))) {
      throw std::invalid_argument("tree and permutation outputs must differ");
    }
    pixie::io::StagedArtifact tfile(dest, tree), pfile(ppath, p);
    tfile.commit_pair(pfile);
    return;
  }
  if (*inspect) {
    auto artifact = OpenArtifact(source, mode);
    auto h = pixie::inspect_artifact(artifact.reader());
    bool permutation = h.kind == pixie::ArtifactKind::kPermutation;
    auto count =
        permutation ? artifact.permutation().size() : artifact.tree().size();
    std::string tag;
    for (unsigned i = 0; i < 8; ++i) {
      tag += char(uint64_t(h.kind) >> (8 * i));
    }
    output << "{\"signature\":\"" << tag
           << "\",\"format_version\":" << unsigned(h.version)
           << ",\"size_bytes\":" << h.size_bytes << ",\"size\":" << count
           << "}\n";
    return;
  }
  auto tree =
      OpenArtifact(source, mode).tree().with_permutation(std::move(mapping));
  using pixie::adapters::NavigationUse;
  auto context = tree.traversal_context(
      *query ? NavigationUse::kQueries : NavigationUse::kSinglePass,
      cache_size);
  if (*print || *draw) {
    using pixie::adapters::TreeDisplayFormat;
    pixie::adapters::TreeTextStyle style{};
    if (color && *print) {
      style = {"\033[1;36m", "\033[36m", kYellow, "\033[2m", kReset};
    }
    write_tree_display(
        output, context,
        *print ? TreeDisplayFormat::kText : TreeDisplayFormat::kDot, root,
        max_nodes, style);
    return;
  }
  std::ifstream qfile;
  std::istream* in = &input;
  if (queries != "-") {
    qfile.open(queries);
    if (!qfile) {
      throw std::invalid_argument("cannot open " + queries);
    }
    in = &qfile;
  }
  simdjson::dom::parser parser;
  std::string line;
  size_t n = 0;
  while (std::getline(*in, line)) {
    ++n;
    if (line.find_first_not_of(" \t\r") == std::string::npos) {
      continue;
    }
    try {
      output << answer(context, parser.parse(line).value()) << '\n';
    } catch (const std::exception& e) {
      throw std::invalid_argument("query line " + std::to_string(n) + ": " +
                                  e.what());
    }
  }
  if (in->bad()) {
    throw std::runtime_error("failed reading queries");
  }
}
}  // namespace pixie_cli
