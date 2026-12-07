#pragma once

#include "protocol/resp_types.h"

#include <string>

namespace miniredis::protocol {

class RESPEncoder {
public:
    [[nodiscard]] std::string Encode(const RespValue& value) const;
};

}  // namespace miniredis::protocol
