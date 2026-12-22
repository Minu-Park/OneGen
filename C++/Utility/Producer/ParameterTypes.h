#pragma once

/** @file ParameterTypes.h @brief Copied parameter observations and checked-write outcomes. */

#include "OneGenNode.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace onegen::producer {

/** @brief Copies one feature with complete selector context and selected stream generation. */
struct NodeObservation {
  FeatureNode node;
  std::uint32_t stream_index = 0;
  std::uint64_t stream_generation = 0;
};

/** @brief One module's cached parameter snapshot; each scalar node is observed once. */
struct ParameterModuleSnapshot {
  FeatureNode root;
  std::map<std::string, FeatureNode> nodes;
};

/** @brief Cached snapshot of the three camera parameter modules for one inventory pass. */
struct ParameterFeatureSnapshot {
  std::vector<ParameterModuleSnapshot> modules;
  std::uint32_t stream_index = 0;
  std::uint64_t stream_generation = 0;
  bool cancelled = false;
};

/** @brief Selected GenTL data stream index and per-lease selection generation. */
struct StreamSelection {
  std::uint32_t index = 0;
  std::uint64_t generation = 0;
  bool operator==(const StreamSelection& other) const
  { return index == other.index && generation == other.generation; }
};

/** @brief Copied scoped module snapshots bound to one selected data stream observation. */
struct ParameterScopeSnapshot {
  /** In requested module order. */
  std::vector<ParameterModuleSnapshot> modules;
  StreamSelection stream;
  bool streamMatched = true;
  bool cancelled = false;
};

/** @brief Distinguishes pre-effect refusal from failed observation or uncertain mutation. */
enum class NodeWriteStatus : std::uint8_t { Success, Conflict, Unavailable, BackendFailure };

/** @brief Reports whether the existing SDK setter completed. */
enum class NodeWriteEffect : std::uint8_t { None, Applied, Unknown };

/** @brief Carries copied post-preparation readback and an explicit mutation outcome. */
struct NodeWriteResult {
  NodeWriteStatus status = NodeWriteStatus::Success;
  NodeWriteEffect effect = NodeWriteEffect::None;
  std::string message;
  std::optional<NodeObservation> observation;
};

}  // namespace onegen::producer
