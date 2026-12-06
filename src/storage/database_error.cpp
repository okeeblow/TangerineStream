#include "storage/sqlite_statement.hpp"
#include "storage/migrations.hpp"
#include <windows.h>

namespace tangerine {
namespace {
void logDatabaseError(const std::string& detail) {
    OutputDebugStringA(("Tangerine Stream database: " + detail + "\n").c_str());
}
}

[[noreturn]] void incompatibleSchema(const std::string& detail) {
    logDatabaseError(detail);
    throw IncompatibleLibrary("This version of Tangerine Stream cannot open the library because its database layout is different.");
}

[[noreturn]] void databaseError(sqlite3* db) {
    const int result = db ? sqlite3_extended_errcode(db) & 0xff : SQLITE_NOMEM;
    logDatabaseError(db ? sqlite3_errmsg(db) : "Could not allocate a database connection");
    const char* message;
    switch (result) {
    case SQLITE_BUSY: case SQLITE_LOCKED:
        message = "The library is busy. Try again in a moment."; break;
    case SQLITE_FULL:
        message = "There is too little free disk space to save the library."; break;
    case SQLITE_CANTOPEN: case SQLITE_READONLY: case SQLITE_IOERR: case SQLITE_PERM:
        message = "Tangerine Stream could not access the library. Check that the profile folder is available and writable."; break;
    case SQLITE_NOMEM:
        message = "There is too little memory to open or update the library."; break;
    case SQLITE_CORRUPT: case SQLITE_NOTADB:
        throw IncompatibleLibrary("Tangerine Stream could not read the library database.");
    default:
        message = "Tangerine Stream could not complete this library operation. Restart the player to check the library."; break;
    }
    throw DatabaseError(result, message);
}
}
