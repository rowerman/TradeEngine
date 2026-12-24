#include "te/coro/version.h"

namespace te::coro {

const char* Version() noexcept {
    return kVersionString;
}

}  // namespace te::coro
