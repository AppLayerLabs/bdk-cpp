/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef SNAPSHOTPUBLICATION_H
#define SNAPSHOTPUBLICATION_H

#include <cstdint>
#include <filesystem>

/**
 * Snapshot publication certificate. Node-local storage only,
 * so there is no activation height.
 *
 * Files, all holding exactly "v1:<height>\n":
 *  - attempt marker `<snapshots>/.publication-attempt-v1-<height>`. The writer
 *    installs it (synced file, atomic rename, snapshots-root fsync) on every
 *    attempt, before it renames anything into the numeric name `<height>`.
 *  - certificate `<snapshots>/<height>/.publication-certified-v1`. The writer
 *    installs it (synced file, atomic rename, generation-directory fsync) only
 *    after the staged DB was synced and closed, renamed to `<height>` and the
 *    snapshots root was fsynced.
 *
 * Selection rule for numeric generation `<height>`:
 *  - no attempt marker for that height: a generation from before the upgrade
 *    (legacy). It stays trusted, as before, without action or resync;
 *  - an exact marker and an exact certificate: certified, selectable;
 *  - otherwise (missing or foreign certificate, malformed marker): never
 *    selectable.
 * Because the marker for a height is durable before the upgraded writer can
 * expose that numeric name, an upgraded generation left uncertified by an error
 * or a crash is never taken for legacy, at any height. A per-height marker
 * rather than one "certification began at height H" marker also covers a node
 * that later publishes below H again (for example after restarting from an
 * older snapshot).
 */
namespace SnapshotPublication {
  /// True for a legacy or certified generation. Throws when the publication
  /// evidence cannot be read; callers treat that as not selectable.
  bool isSelectable(const std::filesystem::path& snapshotsRoot, uint64_t height);
}

#endif // SNAPSHOTPUBLICATION_H
