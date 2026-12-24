#pragma once

#include "alvr_server/bindings.h"
#include <cstdint>
#include <vector>

std::vector<int8_t> BuildFoveationQpMap(const FfiFoveatedEncodingParams& params, unsigned int bias);
