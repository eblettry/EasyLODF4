#pragma once
// Error-driven mesh simplification (meshoptimizer, absolute error), shared by auto LOD models and
// terrain LOD tiles: the kept triangles over compacted vertices, in first-use order.
#include <array>
#include <cstdint>
#include <vector>

namespace lodlite::lod {

struct SimplifiedMesh {
	std::vector<std::array<uint32_t, 3>> triangles;  // indices into source
	std::vector<uint32_t> source;                    // new vertex -> old vertex
	std::vector<uint32_t> remap;                     // old vertex -> new (kDropped: no triangle uses it)
	static constexpr uint32_t kDropped = UINT32_MAX;
};

// error: world (model) units the surface may move. prune: also remove disconnected parts smaller
// than the error.
SimplifiedMesh simplifyMesh(const std::vector<std::array<float, 3>>& positions, const std::vector<std::array<uint32_t, 3>>& triangles, float error, bool prune);

// Target-budget simplification for AutoLod: allows collapsing across UV/normal splits
// (meshopt_SimplifyPermissive), never prunes whole parts wholesale, and falls back to spatial
// clustering (meshopt_simplifySloppy) when disconnected sub-parts stall topological simplification.
SimplifiedMesh simplifyMeshForLod(const std::vector<std::array<float, 3>>& positions, const std::vector<std::array<uint32_t, 3>>& triangles,
	size_t targetTriangles, float error, bool allowSloppy);

// Target-budget simplification that keeps the texture mapping: UV and normal splits stay split
// (no collapse across a seam), and UV and normal changes count towards the error with these
// weights (per unit of UV, per unit of normal, against position error relative to the mesh's
// size), so collapses that would stretch the texture lose to ones that do not. Never clusters.
SimplifiedMesh simplifyMeshKeepingUvs(const std::vector<std::array<float, 3>>& positions, const std::vector<std::array<float, 2>>& uvs,
	const std::vector<std::array<float, 3>>& normals, const std::vector<std::array<uint32_t, 3>>& triangles, size_t targetTriangles, float error,
	float uvWeight, float normalWeight, bool permissive = false);

}
