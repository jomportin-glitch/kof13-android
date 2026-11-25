#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "nxgame.h"

namespace kof13 {

// Extracts Maxwell bytecode and NVN control sections from both RomFS shader containers (.pso / .vso / .bnsh / .bnshgz)
// and embedded BNSH containers inside ExeFS modules (e.g. main), writes out_dir/bnsh/code_<sha1>.bin + ctrl_<sha1>.bin +
// manifest.tsv for spirv_harness. Returns the number of unique code blocks extracted, or -1 with `error` set.
long extract_shaders(const nxi::GameImage& game, const std::string& out_dir,
                     const std::function<void(int done, int total)>& progress, std::string& error);

}  // namespace kof13
