#include "te/io_uring/ops_file.h"

#include <linux/io_uring.h>

namespace te::io_uring {

static_assert(ToFsyncFlagBits(FsyncFlag::kDatasync) == IORING_FSYNC_DATASYNC,
              "FsyncFlag::kDatasync must match IORING_FSYNC_DATASYNC");

}  // namespace te::io_uring
