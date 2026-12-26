#pragma once

#include "tp/tp.hpp"

#include <vector>

namespace splav::tp
{

bool isDyn(const TypePtr& type);
void placeTypes(std::vector<TypeEntry>& types, const std::vector<RecordShape>& shapes);

}
