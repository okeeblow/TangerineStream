#pragma once
#include "core/model.hpp"

struct sqlite3;

namespace tangerine {
class NewerLibrary : public Error {
public:
    using Error::Error;
};
void migrateLibrary(sqlite3* db);
}
