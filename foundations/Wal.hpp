// The write-ahead log of a database in a data directory (sql -D, pgserver -D): a snapshot of its last checkpoint and the redo records of what changed it since; recovery loads the snapshot, replays the log and drops the transactions that did not end

#pragma once

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

class Database;

namespace Wal {

/// The kinds of records
enum Record : uint8_t {
    Writes = 1,         // the rows a statement wrote: operations (Op) on tables, by name
    Statement = 2,      // a statement that changes the catalog or branches, replayed as SQL: its branch, alter_column_type, its text
    FollowUpFailed = 3, // the follow-up statements of the statement before failed, which was undone
    Begin = 4,          // a transaction: its private branch and the branch it forks
    Commit = 5,         // the merge of the transaction's branch into its parent, which drops it
    Rollback = 6        // the drop of the transaction's branch
};

/// The operations of a Writes record
enum Op : uint8_t { Insert = 1, Update = 2, Delete = 3, DeadRows = 4 };

void putU8(std::string & out, uint8_t value);
void putU32(std::string & out, uint32_t value);
void putU64(std::string & out, uint64_t value);
void putString(std::string & out, std::string_view value);

/// Reads what the put functions wrote; throws at the end
struct Cursor {
    std::string_view rest;
    uint8_t u8();
    uint32_t u32();
    uint64_t u64();
    std::string string();
};

/// The log file of a data directory, appended to under the latches of the statements so that its order is theirs, and synced by one thread for all that wait (group commit)
class Log {
public:
    /// Opens or creates the log of generation \p generation in the directory, holding \p lock (its lock file); \p end: the end of its valid records
    Log(std::string directory, uint64_t generation, int lock, uint64_t end);
    ~Log();

    /// \returns The end of the record in the log, for flush(); throws if the log has failed
    uint64_t append(const std::string & payload);

    /// Waits until the log is on disk up to \p end; throws if writing it fails, after which the log refuses records
    void flush(uint64_t end);

    /// \returns The bytes of the log since the checkpoint
    uint64_t size();

    /// \returns Whether writing the log failed, after which the database takes no writes
    bool failed();

    /// Writes a snapshot of the database as the checkpoint of the next generation and starts its empty log; the caller holds the catalog latch exclusive
    void checkpoint(Database & db);

    const std::string & directory() const { return _directory; }
    uint64_t generation() const { return _generation; }

private:
    void openFile(uint64_t end);

    std::string _directory;
    uint64_t _generation;
    int _lock;
    int _fd = -1;
    std::mutex _mutex;
    std::condition_variable _flushed;
    std::string _buffer;    // appended, not yet written
    // positions grow across checkpoints, so that a thread may await one of an earlier file: the file holds them from _base on
    uint64_t _base = 0;
    uint64_t _end = 0;      // of the appended records
    uint64_t _durable = 0;  // synced up to here
    bool _flushing = false;
    std::string _failure;   // why the log refuses records
};

/// Opens the data directory, creating it if needed: loads the snapshot of its checkpoint, replays its log, drops the transactions that did not end and attaches the log. \returns The database
std::unique_ptr<Database> open(const std::string & directory);

/// Moves the log of \p from to \p to, which replaces it (\load), and makes a checkpoint of \p to
void replace(Database & from, Database & to);

/// Appends the record to the log of the database, if it has one, to be awaited by awaitDurable() on this thread
void append(Database & db, const std::string & payload);

/// Waits until the records this thread appended are on disk
void awaitDurable();

/// Forgets the records this thread appended without waiting for them (a statement of a transaction: its commit waits)
void forgetPending();

/// \returns A record of the kind with the strings
std::string record(Record kind, std::initializer_list<std::string_view> strings = {});

/// The statement that runs on this thread, outermost: a Statement record holds its text if it changes the catalog or branches
class StatementScope {
public:
    StatementScope(const std::string & text, const std::string & branch);
    ~StatementScope();
    /// \returns The text and branch of the statement, or nullptr inside the follow-ups of a statement and nested statements
    static const StatementScope * current();
    /// Statements that run meanwhile get no records: the follow-ups of a statement, which its record replays
    class Quiet {
    public:
        Quiet();
        ~Quiet();
    private:
        bool _previous;
    };
    const std::string text, branch;
private:
    const StatementScope * _previous;
};

/// \returns Whether the rows the statements on this thread write get redo records
bool recordsRows();

/// the size of the log after which a statement writes a checkpoint (QueryCompiler::checkpoint): TARDISDB_CHECKPOINT_SIZE, suffix K, M or G; 1 GiB by default
extern uint64_t checkpointBytes;

} // end namespace Wal
