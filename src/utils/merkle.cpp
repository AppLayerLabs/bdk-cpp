/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "merkle.h"

std::vector<Hash> Merkle::newLayer(const std::vector<Hash>& layer) const {
  std::vector<Hash> ret;
  for (uint64_t i = 0; i < layer.size(); i += 2) ret.emplace_back((
    (i + 1 < layer.size())
      ? Utils::sha3(
        // Lambda to concatenate
        Bytes([&]() {
          return Utils::makeBytes(bytes::join(
            std::min(layer[i], layer[i + 1]),
            std::max(layer[i], layer[i + 1])
          ));
        }()
      ))
      : layer[i]
  ));
  return ret;
}

Merkle::Merkle(const std::vector<Hash>& leaves) {
  // Mount the base leaves
  std::vector<Hash> tmp;
  for (const Hash& leaf : leaves) {
    Hash leafHash = Utils::sha3(leaf);
    tmp.emplace_back(std::move(leafHash));
  }
  this->tree_.emplace_back(tmp);
  // Make the layers up to root
  while (this->tree_.back().size() > 1) this->tree_.emplace_back(newLayer(this->tree_.back()));
}

std::vector<Hash> Merkle::getProof(const uint64_t leafIndex) const {
  // An empty tree has no leaves, and an out-of-range index has no proof.
  // Comparing against size() directly avoids underflowing size() - 1.
  if (this->tree_.empty() || this->tree_.front().empty()) return {};
  if (leafIndex >= this->tree_.front().size()) return {};
  std::vector<Hash> ret;
  uint64_t pos = leafIndex;
  // Walk from the leaf layer upwards. When a layer has an unpaired final
  // node, newLayer() carries that node to the next layer unchanged, so it
  // has no sibling: skip the level without pushing a hash and keep
  // advancing. Otherwise include the sibling and move to its parent.
  for (const std::vector<Hash>& layer : this->tree_) {
    if (layer.size() <= 1) break;
    const uint64_t sibling = pos ^ 1;
    if (sibling < layer.size()) ret.push_back(layer[sibling]);
    pos /= 2;
  }
  return ret;
}

bool Merkle::verify(const std::vector<Hash>& proof, const Hash& leaf, const Hash& root) {
  Hash computedHash = leaf;
  for (const Hash& hash : proof) computedHash = Utils::sha3(
    // Lambda to concatenate
    Bytes([&]() {
      return Utils::makeBytes(bytes::join(
        std::min(computedHash, hash),
        std::max(computedHash, hash)
      ));
    }())
  );
  return computedHash == root;
}

