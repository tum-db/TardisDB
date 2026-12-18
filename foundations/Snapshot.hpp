// The whole database in one file (\store and \load of the sql shell): branches, schemas, versions, membership and indexes, as this build holds them

#pragma once

#include <memory>
#include <string>

class Database;
class Table;

class Snapshot {
public:
    /// Writes the database to \p path, through a temporary file beside it; no statement may run meanwhile
    static void store(Database & db, const std::string & path);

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
