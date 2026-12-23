// The whole database in one file (\store and \load of the sql shell): branches, schemas, versions, membership and indexes, as this build holds them

#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "sql/SqlType.hpp"

class Database;
class Table;
namespace Native { namespace Sql { class Value; using value_op_t = std::unique_ptr<Value>; } }

class Snapshot {
public:
    /// Writes the database to \p path, through a temporary file beside it; no statement may run meanwhile
    static void store(Database & db, const std::string & path);

    /// As store(), for the caller that holds the catalog latch exclusive; \p sync: the file and its directory are on disk when it returns (checkpoints, Wal.hpp)
    static void write(Database & db, const std::string & path, bool sync);

    /// Syncs the file, or the directory of \p path, to disk; throws if that fails
    static void syncFile(const std::string & path);
    static void syncDirectory(const std::string & path);

    /// Appends the value as a column of the type whose elements hold \p size bytes stores it, then the bytes of the text, array or lambda it points to (rows of the write-ahead log; needs no module)
    static void encodeValue(std::string & out, const Native::Sql::Value & value, Sql::SqlType type, size_t size);

    /// \returns The value encodeValue() appended at the start of \p in, which it advances past it
    static Native::Sql::value_op_t decodeValue(std::string_view & in, Sql::SqlType type, size_t size);

    /// \returns The database stored in \p path; throws if the file is no snapshot of a build with the same membership
    static std::unique_ptr<Database> load(const std::string & path);

    /// \returns Whether the file at \p path starts as a snapshot does
    static bool isSnapshot(const std::string & path);

    /// The buffered encoding of the file
    class Writer;
    class Reader;

private:
    static void storeTable(Writer & out, const Table & table);
    static void loadTable(Reader & in, Table & table, uint32_t version);
};
