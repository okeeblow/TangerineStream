#pragma once
#include "core/model.hpp"

struct sqlite3;

namespace tangerine {
class IncompatibleLibrary : public Error {
public:
    using Error::Error;
};
class NewerLibrary : public IncompatibleLibrary {
public:
    using IncompatibleLibrary::IncompatibleLibrary;
};
void migrateLibrary(sqlite3* db);
[[noreturn]] void incompatibleSchema(const std::string& detail);
}
