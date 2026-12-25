#pragma once

#include <pixie/decision_tree.h>

#include <cstddef>
#include <vector>

namespace pixie::decision_tree {
class Model;
}

namespace pixie_cli {

// Borrow the resident model and resolve the output layout once per request.
class ForestScorer {
 public:
  ForestScorer(const pixie::decision_tree::Model& model,
               std::size_t limit,
               bool per_tree,
               pixie::decision_tree::Accumulation accumulation);
  std::size_t columns() const { return columns_; }

  template <class T>
  void score(const std::vector<T>& data,
             std::size_t rows,
             std::vector<double>& scores) const;

 private:
  const pixie::decision_tree::Model& model_;
  std::size_t limit_;
  bool per_tree_;
  pixie::decision_tree::Accumulation accumulation_;
  std::size_t columns_;
};
}  // namespace pixie_cli
