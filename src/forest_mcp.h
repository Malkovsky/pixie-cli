#pragma once

#include <iosfwd>

namespace pixie::decision_tree {
class Model;
}

namespace pixie_cli {
void ServeForest(const pixie::decision_tree::Model& model,
                 std::istream& input,
                 std::ostream& output);
}
