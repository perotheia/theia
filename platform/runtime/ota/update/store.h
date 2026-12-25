// The board's record in the vehicle's shared store: etcd, key update/<board>, through per.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace theia::update {

// per answers at one of these machine numbers; the first one there is asked. False: nobody there, or its store is away.
bool store_put(const std::vector<uint32_t>& machines, const std::string& key, const std::string& value);
bool store_get(const std::vector<uint32_t>& machines, const std::string& key, std::string& value);   // "" = never written

}  // namespace theia::update
