#pragma once

#include <cstdint>
#include <string>

#include "repl/slave_replicator.h"

namespace repl {

bool PollReplicaOnce(const std::string& master_host, std::uint16_t master_port,
                     const std::string& replica_id, SlaveReplicator* slave);

}  // namespace repl
