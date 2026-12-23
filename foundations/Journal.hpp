// The writes of a statement that writes rows (INSERT, UPDATE, DELETE, COPY): undone if it fails, so that the statement is atomic, and its redo record for the write-ahead log (Wal.hpp) once it succeeds

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "foundations/Database.hpp"

namespace Native { namespace Sql { class SqlTuple; } }
struct VersionedTupleStorage;

/// The writes of a statement that fails are undone (switch for comparisons: SET atomic_statements, for the statements of the thread); a database with a data directory journals them anyway, for its log
extern thread_local bool atomic_statements;

class Journal {
public:
    /// Where the values a write replaced are: in a version, in place of the columns as save() kept them, or as bytes of a version that saveBytes() kept
    enum class Source : uint8_t { None, Version, Columns, Bytes };

    /// Records the writes of the statement on this thread, and on the workers of its parallel pipelines, until commit() or rollback(); \p redo: also their redo record
    Journal(Database & db, bool redo);

    /// Undoes the writes unless commit() or rollback() was called
    ~Journal();

    Journal(const Journal &) = delete;
    Journal & operator=(const Journal &) = delete;

    /// \returns The journal that records the writes of the table: that of the statement on this thread, unless the table is temporary; or nullptr
    static Journal * of(const Table & table) {
        Journal * journal = _current;
        return journal == nullptr || table.temporary || &table.getDatabase() != &journal->_db ? nullptr : journal;
    }

    /// \returns The journal of the statement on this thread, or nullptr
    static Journal * current() { return _current; }

    /// Makes \p journal that of this thread (a worker of a parallel pipeline); \returns The previous one
    static Journal * exchange(Journal * journal);

    // The writes, recorded by version_management right after each

    /// The branch inserted the tuple as \p tid
    void inserted(Table & table, branch_id_t branch, tid_t tid, const Native::Sql::SqlTuple & tuple);

    /// The branch deleted the tuple, which it contained before if \p member
    void deleted(Table & table, branch_id_t branch, tid_t tid, bool member);

    /// The branch wrote the values in place of the tuple; the previous ones are in \p from (Source::Version) or at \p saved (Source::Columns)
    void wroteInPlace(Table & table, branch_id_t branch, tid_t tid, Source source, const VersionedTupleStorage * from, size_t saved,
                      const Native::Sql::SqlTuple & tuple);

    /// Main wrote the tuple into the in-place writes of the statement (InPlaceWrites), which its end completes
    void wroteDeferred(Table & table, tid_t tid, const Native::Sql::SqlTuple & tuple);

    /// The branch wrote \p version of the tuple; the previous values are in \p from (Source::Version), or at \p saved as save() or saveBytes() kept them
    void wroteVersion(Table & table, branch_id_t branch, tid_t tid, VersionedTupleStorage * version, Source source,
                      const VersionedTupleStorage * from, size_t saved, const Native::Sql::SqlTuple & tuple);

    /// Keeps the values in place of the tuple, before a write replaces them: \returns Their position, for Source::Columns
    size_t save(const Table & table, tid_t tid);

    /// Keeps the bytes of a version, before a write replaces them: \returns Their position, for Source::Bytes
    size_t saveBytes(const void * data, size_t size);

    /// The write list of the identifier is about to change (record_write())
    void listing(Table & table, ident_t ident);

    /// The write list of deletes of the identifier gained or (\p present) lost the tuple
    void unlisted(Table & table, ident_t ident, tid_t tid, bool present);

    /// The statement succeeded: \returns Its redo record (empty if it wrote nothing or records no redo)
    std::string commit();

    /// The statement failed: undoes its writes, newest first. \returns The redo record of the rows its inserts leave behind, members of no branch (empty if none)
    std::string rollback() noexcept;

private:
    /// What to undo, in 40 bytes: a statement may write millions of tuples, mostly one after the other, whose entries are runs
    struct Undo {
        enum Kind : uint8_t { Insert, InPlace, Deferred, Version, Delete, Writes, Deletes };
        Table * table;
        tid_t tid;             // the first of a run
        uint64_t value;        // Insert: rows; Writes: the length of the list; Source::Columns and Source::Bytes: the position of the saved values; Source::Version: the version
        union {
            VersionedTupleStorage * version; // Version
            uint64_t count;                  // InPlace from Source::Columns, Delete and Deletes: the tuples of the run
        };
        uint32_t branch;       // Writes and Deletes: the identifier
        Kind kind;
        Source source;
        bool flag;             // Delete: the branch contained the tuples; Deletes: the list held the tuple
    };
    static_assert(sizeof(Undo) == 40, "undo entries stay small");

    void push(Undo::Kind kind, Table & table, uint32_t branch, tid_t tid, uint64_t value = 0, VersionedTupleStorage * version = nullptr,
              Source source = Source::None, bool flag = false);
    /// The redo operation of a write: its table, branch and tuple
    void redo(uint8_t op, Table & table, branch_id_t branch, tid_t tid, const Native::Sql::SqlTuple * tuple);
    void undo(const Undo & entry);
    /// \returns The redo record of the operations so far
    std::string encode();

    static thread_local Journal * _current;

    // one thread writes at a time: the workers of COPY take turns under a mutex, and updates and deletes run on the statement's thread
    Database & _db;
    const bool _redo;
    Journal * _previous;
    bool _ended = false;
    std::vector<Undo> _undo;
    std::vector<uint8_t> _saved;
    std::vector<std::pair<const Table *, ident_t>> _listed; // whose write lists were saved
    std::pair<const Table *, ident_t> _lastListed{nullptr, invalid_ident};
    std::vector<const Table *> _deferred;                   // whose in-place writes have an entry
    const Table * _savedTable = nullptr;                    // the table of the last save(), with its element sizes and their sum
    std::vector<size_t> _savedSizes;
    size_t _savedRow = 0;
    std::vector<Table *> _tables;                           // of the redo operations
    std::string _ops;                                       // the redo operations
    uint64_t _opCount = 0;
};
