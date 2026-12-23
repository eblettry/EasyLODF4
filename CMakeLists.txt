cmake_minimum_required(VERSION 3.24)
project(LodLite VERSION 0.7.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# EASYLODF4_ONLY: only the Fallout 4 tool (lodlite_fo4 -> EasyLODF4.exe), with the static C++
# runtime (no redistributable to install) and no DirectXTex; use the x64-windows-static triplet
# and VCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON. The release workflow builds it this way.
option(EASYLODF4_ONLY "Build only EasyLODF4, with the static runtime" OFF)
if(EASYLODF4_ONLY)
	set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
	set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)

find_package(ZLIB REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(nifly CONFIG REQUIRED)
if(NOT EASYLODF4_ONLY)
	find_package(directxtex CONFIG REQUIRED)
	find_package(nlohmann_json CONFIG REQUIRED)
endif()

# Core: no game or CommonLib dependency, so the CLI and the SKSE plugin share it.
add_library(lodlite_core STATIC
	src/core/util/MappedFile.cpp
	src/core/esp/Plugin.cpp
	src/core/esp/LoadOrder.cpp
	src/core/esp/FormKeys.cpp
	src/core/world/Builder.cpp
	src/core/world/Terrain.cpp
	src/core/world/TerrainLayers.cpp
	src/core/world/LandWalk.cpp
	src/core/world/Occlusion.cpp
	src/core/vfs/Mo2Instance.cpp
	src/core/vfs/Bsa.cpp
	src/core/vfs/Ba2.cpp
	src/core/vfs/GameData.cpp
	src/core/material/Material.cpp
	src/core/util/ZipWriter.cpp
	src/core/vfs/Mo2Assets.cpp)
target_include_directories(lodlite_core PUBLIC src/core)
target_compile_definitions(lodlite_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(lodlite_core PUBLIC /W4 /permissive- /utf-8)
target_link_libraries(lodlite_core PUBLIC ZLIB::ZLIB lz4::lz4)

# NIF access: the only module that sees nifly (GPL-3.0). C++17: nifly's headers
# do not compile under C++20 comparison rules.
add_library(lodlite_nif STATIC src/nif/NifRead.cpp src/nif/NifTerrain.cpp)
set_target_properties(lodlite_nif PROPERTIES CXX_STANDARD 17)
target_include_directories(lodlite_nif PUBLIC src/nif)
target_compile_options(lodlite_nif PRIVATE /W3 /utf-8 /wd4267 /wd4244)
target_link_libraries(lodlite_nif PRIVATE nifly)

if(NOT EASYLODF4_ONLY)
# Offline GPU rendering (D3D11): model views for tree billboards and impostors, image
# files. Sees only the plain NIF types, not nifly.
add_library(lodlite_render STATIC src/render/Gpu.cpp src/render/ViewBaker.cpp src/render/CrownShade.cpp src/render/ImageOps.cpp
	src/render/LinearImage.cpp src/render/ImageIo.cpp src/render/AlphaCoverage.cpp)
target_include_directories(lodlite_render PUBLIC src/render)
target_compile_definitions(lodlite_render PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(lodlite_render PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lodlite_render PUBLIC lodlite_nif PRIVATE Microsoft::DirectXTex d3d11 dxgi d3dcompiler ole32)
endif()

# Vendored: meshoptimizer 1.3 (simplifier, remesher) and xatlas (UV unwrap), both MIT.
file(GLOB MESHOPT_SOURCES CONFIGURE_DEPENDS third_party/meshoptimizer/*.cpp)
add_library(meshoptimizer STATIC ${MESHOPT_SOURCES})
target_include_directories(meshoptimizer PUBLIC third_party/meshoptimizer)
if(NOT EASYLODF4_ONLY)
add_library(xatlas STATIC third_party/xatlas/xatlas.cpp)
target_include_directories(xatlas PUBLIC third_party/xatlas)

# LOD builders: world model + NIF data -> engine LOD files.
add_library(lodlite_lod STATIC src/lod/AutoLod.cpp src/lod/MeshSimplify.cpp src/lod/ObjectChunk.cpp src/lod/LodModels.cpp src/lod/ModelShapes.cpp src/lod/TreeBillboards.cpp
	src/lod/TreeImpostors.cpp src/lod/Impostors.cpp src/lod/ImpostorLod.cpp src/lod/TreeAtlas.cpp src/lod/WorldLod.cpp src/lod/LodAudit.cpp src/lod/OracleDiff.cpp src/lod/LodCompare.cpp src/lod/LodMaterials.cpp src/lod/StandIns.cpp src/lod/MidRing.cpp src/lod/DynamicLod.cpp src/lod/BosSwaps.cpp src/lod/LodCover.cpp src/lod/TexGenRules.cpp src/lod/TexGenDerive.cpp
	src/lod/TexGenDerivedRules.cpp src/lod/TexGenTextures.cpp src/lod/ObjectAtlas.cpp src/lod/WorldSelection.cpp src/lod/LodSettings.cpp src/lod/OcclusionTree.cpp src/lod/OcclusionCompute.cpp src/lod/OcclusionFile.cpp src/lod/PbrPatcher.cpp
	src/lod/LodOutput.cpp src/lod/OutputStats.cpp src/lod/TerrainTile.cpp src/lod/TerrainMaterial.cpp src/lod/TerrainBake.cpp src/lod/TerrainLod.cpp)
target_include_directories(lodlite_lod PUBLIC src/lod)
target_link_libraries(lodlite_lod PUBLIC lodlite_core lodlite_nif lodlite_render PRIVATE nlohmann_json::nlohmann_json meshoptimizer xatlas)

# Offline harness: runs the core against an MO2 instance, outside the game.
add_executable(lodlite_cli
	src/cli/Audit.cpp
	src/cli/Bake.cpp
	src/cli/Impostor.cpp
	src/cli/Chunk.cpp
	src/cli/Cli.cpp
	src/cli/Files.cpp
	src/cli/LodCompare.cpp
	src/cli/main.cpp
	src/cli/NifDump.cpp
	src/cli/NifMesh.cpp
	src/cli/Occlusion.cpp
	src/cli/Oracle.cpp
	src/cli/OutStats.cpp
	src/cli/PbrCheck.cpp
	src/cli/Refs.cpp
	src/cli/Rules.cpp
	src/cli/Scan.cpp
	src/cli/Sizes.cpp
	src/cli/TerrainTile.cpp
	src/cli/AltTex.cpp
	src/cli/TopPng.cpp
	src/cli/VcProbe.cpp
	src/cli/World.cpp
	src/cli/WorldInputs.cpp
	src/cli/lodlite_cli.manifest)
target_link_libraries(lodlite_cli PRIVATE lodlite_lod)
target_link_options(lodlite_cli PRIVATE $<$<CONFIG:Release>:/PDBALTPATH:lodlite_cli.pdb>)
endif()

# EasyLODF4: Fallout 4 LOD from a deployed game folder (Vortex or a manual install): no MO2, no GPU.
add_executable(lodlite_fo4 src/fo4/main.cpp src/fo4/ObjectLod.cpp src/fo4/SaveGame.cpp src/fo4/GrassAtlas.cpp src/fo4/Gui.cpp src/fo4/TexAtlas.cpp src/fo4/BuildCache.cpp src/fo4/Settings.cpp src/fo4/EasyLODF4.rc src/lod/AutoLod.cpp src/lod/TerrainTile.cpp src/lod/MeshSimplify.cpp src/lod/LodSettings.cpp)
target_include_directories(lodlite_fo4 PRIVATE src/lod src/fo4)
target_compile_options(lodlite_fo4 PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lodlite_fo4 PRIVATE lodlite_core lodlite_nif meshoptimizer comctl32 gdi32 shell32 ole32 advapi32 uuid)
# EasyLODF4.rc embeds its own manifest (common controls 6, DPI awareness)
# A window program with main() as its entry: double-clicking opens only the window.
target_link_options(lodlite_fo4 PRIVATE /MANIFEST:NO /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
set_target_properties(lodlite_fo4 PROPERTIES OUTPUT_NAME EasyLODF4)

# EasyLODF4's F4SE plugin: background updates after each save (F4SE messaging only, one DLL for the
# original game, next-gen and Anniversary). Static runtime: nothing else to install.
add_library(easylodf4_f4se SHARED src/f4se/Plugin.cpp)
target_compile_options(easylodf4_f4se PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(easylodf4_f4se PRIVATE shell32 ole32 uuid)
set_target_properties(easylodf4_f4se PROPERTIES OUTPUT_NAME EasyLODF4 MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
