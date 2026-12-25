#pragma once

#include <tuple>

#include "foundations/Database.hpp"
#include "queryCompiler/QueryContext.hpp"
#include "runtime/Register.hpp"
#include "runtime/SqlValues.hpp"
#include "runtime/SqlTuple.hpp"
#include "utils/optimistic_lock.hpp"

#include <boost/dynamic_bitset.hpp>

class Table;

struct VersionedTupleStorage {
    const void * next = nullptr;
    const void * next_in_branch = nullptr;
    branch_id_t branch_id;
    branch_id_t creation_ts; // latest branch id during the time of creation
    ident_t ident; // identifier of the branch at the time of creation
    /// the columns of the table when the version was written: columns added later (ALTER TABLE) have
    /// no value in it and read their default; compiled code finds it right before data
    uint32_t columns;
    uint8_t data[0];
};

// similar to VersionedTupleStorage; used by the current 'master' branch entry
struct VersionEntry {
    void * first = nullptr;
    void * prev = nullptr;
    void * next = nullptr;
    VersionedTupleStorage * next_in_branch = nullptr;
    branch_id_t branch_id;
    branch_id_t creation_ts; // latest branch id during the time of creation (same as the length of the branch bitvector)
    ident_t ident; // identifier of the branch at the time of creation
    opt_lock::lock_t lock;
    boost::dynamic_bitset<> branch_visibility;
};

/// \returns The newest element of the chain. Writers of other branches may prepend to the chain at the
/// same time (see prepend_version()), and main may replace its in-place version in the chain by a copy
/// (see InPlaceWrites); everything else changes only under the exclusive latch of the table
inline const void * chain_head(const VersionEntry * entry) {
    return __atomic_load_n(&entry->first, __ATOMIC_ACQUIRE);
}

/// \returns The element after the chain element (the version entry or a VersionedTupleStorage)
inline const void * chain_next(const VersionEntry * entry, const void * element) {
    if (element == entry) return __atomic_load_n(&entry->next, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&static_cast<const VersionedTupleStorage *>(element)->next, __ATOMIC_ACQUIRE);
}

/// The in-place writes of a statement of main that holds the table shared, beside readers of other
/// branches (QueryCompiler::Latching::Branch). Writing a tuple first replaces its in-place version in
/// the chain by a copy, which the readers of the old version find from then on, also through their
/// version maps; the in-place version leaves the chain. At the end of the statement,
/// finish_in_place_writes() waits until the statements that may still read the old version in place
/// have ended (ReaderEpochs) and only then overwrites it and makes it the head of the chain.
/// A tuple main wrote under its current identifier, which no other branch sees, is overwritten at once.
struct InPlaceWrites {
    struct Write {
        tid_t tid;
        VersionedTupleStorage * copy; // of the old in-place version
    };
    std::vector<Write> writes;
    std::vector<uint8_t> tuples; // the new tuples, one per write
    size_t tupleSize = 0;
    std::unordered_map<tid_t, size_t> positions; // tid -> its write
};

/// Completes the in-place writes of the statement and detaches them from the table
void finish_in_place_writes(Table & table, InPlaceWrites & writes);

inline tid_t mark_as_dangling_tid(tid_t tid) {
    return (tid | static_cast<decltype(tid)>(1) << (8*sizeof(decltype(tid))-1));
}

inline tid_t unmark_dangling_tid(tid_t tid) {
    return (tid & ~(static_cast<decltype(tid)>(1) << (8*sizeof(decltype(tid))-1)));
}

inline bool is_marked_as_dangling_tid(tid_t tid) {
    return (static_cast<decltype(tid)>(0) != (tid & static_cast<decltype(tid)>(1) << (8*sizeof(decltype(tid))-1)));
}

inline bool has_lineage_intersection(QueryContext & ctx, VersionEntry * version_entry) {
    return (ctx.executionContext.branch_lineage_bitset.intersects(version_entry->branch_visibility));
}

VersionEntry * get_version_entry(tid_t tid, Table & table);

const void * get_latest_chain_element(const VersionEntry * version_entry, Table & table, QueryContext & ctx);

const void * get_earliest_chain_element(const VersionEntry * version_entry, Table & table, QueryContext & ctx);

//branch_id_t create_branch(std::string name, branch_id_t parent);

// FIXME tuple has to exist in the master branch!
tid_t insert_tuple(Native::Sql::SqlTuple & tuple, Table & table, QueryContext & ctx);
tid_t insert_tuple_with_branchId(Native::Sql::SqlTuple & tuple, Table & table, QueryContext & ctx, branch_id_t branchId);
/// Inserts \p count rows of \p rowSize bytes whose column c a row holds at offsets[c], as Value::store() writes them (a table without indexes and conversions); \p unversioned rows (of a temporary table that only the branch reads, in place) get no version entry and no write list entry
void insert_raw_tuples(Table & table, branch_id_t branch, const uint8_t * rows, size_t count, size_t rowSize, const std::vector<size_t> & offsets,
                       bool unversioned = false);

void update_tuple(tid_t tid, Native::Sql::SqlTuple & tuple, Table & table, QueryContext & ctx);
void update_tuple_with_branchId(tid_t tid, branch_id_t branchId, Native::Sql::SqlTuple & tuple, Table & table, QueryContext & ctx);

// the entire version chain has to be deleted
// the tuple has to be relocated iff branch==master
void delete_tuple(tid_t tid, Table & table, QueryContext & ctx);
void delete_tuple_with_branchId(tid_t tid, branch_id_t branchId, Table & table, QueryContext & ctx);

tid_t merge_tuple(branch_id_t src_branch, branch_id_t dst_branch, tid_t tid, QueryContext ctx);

std::unique_ptr<Native::Sql::SqlTuple> get_latest_tuple(tid_t tid, Table & table, QueryContext & ctx);

/// Returned by get_latest_entry() and get_latest_entry_of_reader() if the branch sees no version of
/// the tuple. With lazy membership, a branch also contains the tuples its parent inserted after the
/// fork, whose versions it does not see; with eager membership, this is an error.
inline const void * const invisible_version = reinterpret_cast<const void *>(uintptr_t(1));

const void *get_latest_entry(tid_t tid, Table & table, branch_id_t branchId, QueryContext & ctx);

/// As get_latest_entry, but leaves the context unchanged, so that threads can share it. The reader is
/// given by its label (interval visibility), its lineageLimits() if not nullptr, or its lineage map.
const void * get_latest_entry_of_reader(tid_t tid, Table & table, branch_id_t branchId, uint64_t reader_label,
                                        const std::unordered_map<branch_id_t, branch_id_t> * lineage,
                                        const uint32_t * limits = nullptr);

/// The branches read by a cross-branch query. Readers are kept in the order of their labels, so
/// that the readers seeing a version form one range of positions.
struct BranchSet {
    std::vector<branch_id_t> branches; // reader at position p
    std::vector<uint64_t> labels;      // label of the reader at position p, ascending
#if COMPILED_LINEAGE
    std::vector<uint32_t> limits;      // without labels: the lineageLimits() of the reader at position p, ...
    size_t stride = 0;                 // ... at limits[p * stride]
#endif
};

/// Splits the readers of a branch set by the version of tuple tid each of them sees, walking the
/// version chain once. Part i is seen by the readers at the positions lo[i]..hi[i]; ptrs[i] is
/// nullptr for the in-place version and the tuple data otherwise. Readers whose bitmap does not
/// contain the tuple are left out; all_present states that all of them contain it.
/// The output arrays hold one entry per reader. Returns the number of parts.
uint32_t get_visible_ranges(tid_t tid, Table & table, const BranchSet & set, bool all_present,
                            const void ** ptrs, uint32_t * lo, uint32_t * hi);

bool is_visible(tid_t tid, Table & table, QueryContext & ctx);

/// Adds the tuple, written by the branch, to the indexes of the branch, unless it has the key of \p previous, the version it saw
void index_tuple(Table & table, branch_id_t branch, tid_t tid, const Native::Sql::SqlTuple & tuple,
                 const Native::Sql::SqlTuple * previous = nullptr);

/// Fills an index from the versions visible in its branch
void build_index(Table & table, BranchIndex & index);

/// A reader of one branch, independent of a query context
class BranchReader {
public:
    BranchReader(const Database & db, branch_id_t branch);

    /// \returns Whether the branch sees a version written by the given branch, at the given time, under the given identifier
    bool sees(branch_id_t creator, branch_id_t creation_ts, ident_t ident) const;

    /// \returns The newest version of the tuple visible in the branch: the version entry for the
    /// in-place version, a VersionedTupleStorage otherwise, or nullptr; the bitmap is not consulted
    const void * visible(const VersionEntry * entry) const;

    /// \returns Whether the branch sees the chain element (the version entry or a VersionedTupleStorage)
    bool sees(const VersionEntry * entry, const void * element) const;

    const branch_id_t branch;

private:
    const Database & _db;
    uint64_t _label = 0;
    std::unordered_map<branch_id_t, branch_id_t> _lineage; // ancestor -> its child on the path to the branch
};

/// \returns The tuple of a chain element of tid (see BranchReader::visible)
std::unique_ptr<Native::Sql::SqlTuple> load_version(tid_t tid, Table & table, const void * element);

/// \returns The version of the tuple that the branch of the reader sees (its bitmap consulted), or nullptr
std::unique_ptr<Native::Sql::SqlTuple> load_visible(tid_t tid, Table & table, const BranchReader & reader);

/// \returns The columns with the tuple's values, as errors show keys: (a, b)=(1, 2)
std::string describe_key(const Table & table, const std::vector<size_t> & columns, const Native::Sql::SqlTuple & tuple);

/// \returns The tuple of the tuple data of a version, with the default of every column added after it
std::unique_ptr<Native::Sql::SqlTuple> load_tuple_data(const Table & table, const void * data);

/// \returns A pointer to the column in the tuple data of a version, or to the default of the column if
/// the version was written before the column was added; tupleData may be nullptr (the in-place
/// version), for which the result is not to be used
llvm::Value * genVersionAttributePtr(const Table & table, llvm::Value * tupleData, size_t column);

/// \returns A tuple of all columns of the table, for a write of the branch: the given values (one per
/// column of the branch, nullptr for none; a value of a nullable column may be one of the not nullable
/// type, see Native::Sql::toColumnValue()) and the default of every other column. Writes keep the
/// values of the columns the branch does not have, since other branches may read them.
std::unique_ptr<Native::Sql::SqlTuple> complete_tuple(const Table & table,
        std::vector<std::pair<ci_p_t, Native::Sql::value_op_t>> values);

/// ALTER TABLE t VERSION b ADD COLUMN: a column of the branch and of the branches forked from it
/// later, see Table::addBranchColumn. \returns The position of the column
size_t add_branch_column(Table & table, branch_id_t branch, const std::string & name, Sql::SqlType type,
                         const Native::Sql::Value & defaultValue);

/// ALTER TABLE t VERSION b ALTER COLUMN c TYPE: a new column of the type in the place of c in the branch, whose versions convert c (with \p conversion over \p columns) on read until written. \returns Its position
size_t alter_column_type(Table & table, branch_id_t branch, size_t column, Sql::SqlType type, const std::string & conversion,
                         std::vector<std::pair<std::string, size_t>> columns);

/// Undoes alter_column_type() of \p column in the branch: the branch has the replaced column again
void revert_column_type(Table & table, branch_id_t branch, size_t column);

/// \returns Whether the tuple holds the value of the column, i.e. the column is not converted, or the version was written with it
bool holds_value(const Table & table, const Native::Sql::SqlTuple & tuple, size_t column);

/// Drops the indexes of the branch on the column (whose values ALTER COLUMN ... TYPE replaced)
void drop_column_indexes(Table & table, branch_id_t branch, size_t column);

/// The outcome of MERGE BRANCH src INTO dst
struct MergeResult {
    size_t updated = 0;
    size_t inserted = 0;
    size_t deleted = 0;
    std::vector<std::string> conflicts; // nothing has been merged if there are any
    size_t resolved = 0;                // conflicts resolved by the policy
    size_t cascaded = 0;                // tuples deleted or updated by the actions of foreign keys
};

/// What a merge does with a conflict: fail (nothing is merged), keep the target's side or take the
/// source's (MERGE ... ON CONFLICT KEEP TARGET | KEEP SOURCE); the other changes are merged.
/// FirstCommitterWins fails as Fail does, and in addition on every tuple both sides wrote since the
/// split, whatever the values: the commit of a transaction (QueryCompiler::commitTransaction), so that
/// of two transactions that write the same tuple only the first commits, as in snapshot isolation
enum class MergePolicy { Fail, KeepTarget, KeepSource, FirstCommitterWins };

/// Merges the changes of src since its common versions with dst into dst. Per tuple, the base is
/// the newest version visible in both branches, or the version of src merged last into dst.
/// Attributes changed on one side only are taken from that side; an attribute changed differently
/// on both sides, or a tuple deleted on one side and changed on the other, is a conflict. With
/// MergePolicy::Fail, the merge is applied only if there are no conflicts; otherwise a conflict takes
/// the target's or the source's side, and the version of src becomes the base of the next merge.
MergeResult merge_branch(Database & db, branch_id_t src, branch_id_t dst, MergePolicy policy = MergePolicy::Fail);

/// Drops the branches (a branch with all its descendants) and removes them from the catalogue.
/// Frees the versions they wrote and then, unless collect_garbage is off, every version of the
/// tuples they or their parent wrote since the fork that no remaining branch needs: a version is
/// needed if a branch sees it, or if it is the newest version two branches share, the base of a
/// merge. Looks only at the tuples written since the fork. \returns The number of freed versions
size_t drop_branches(Database & db, const std::vector<branch_id_t> & branches);

/// DROP BRANCH collects the versions no branch needs (switch for comparisons)
extern bool collect_garbage;

/// A branch that writes a tuple again under the same identifier overwrites its version instead of
/// adding one: no other branch sees it (switch for comparisons)
extern bool overwrite_own_versions;

/// \returns The number of versions in chains (all tables of all databases)
size_t live_versions();

/// \returns The memory the versions in chains hold, as allocated
size_t live_version_bytes();

/// A branch gets a version map once this many scans of it were compiled (0: never)
extern size_t version_map_after_scans;

/// Builds the version map of the branch: per tuple, a pointer to the version the branch reads, so
/// that its scans need no chain walk; no tuple data is copied. What a branch reads changes only by its
/// own writes, since all other branches write under identifiers it does not see; the writes of the
/// branch, inserts and the in-place writes of the root maintain the map.
void build_version_map(Table & table, branch_id_t branch);

/// The two steps of build_version_map(): the walk over all chains, and adding the map under the scan
/// latch, which redirects the entries of in-place versions main has moved into the chain since the
/// walk. If the branch has a map already, it is kept.
std::vector<uintptr_t> compute_version_map(Table & table, branch_id_t branch);
void add_version_map(Table & table, branch_id_t branch, std::vector<uintptr_t> versions);

/// Counts a compiled scan of the branch and builds its version map when version_map_after_scans is reached
void prepare_scan(Table & table, branch_id_t branch);

/// \returns The tuples in which the branches may differ, ascending: those written under an identifier
/// that is an ancestor of one of the branches only, i.e. after the fork at which their paths split
std::vector<tid_t> diverging_tuples(Table & table, branch_id_t a, branch_id_t b);

/// \returns Whether the branch wrote or deleted a tuple of the table since it and \p other split, or its columns differ from those of \p other
bool changed_since_split(Table & table, branch_id_t branch, branch_id_t other);

/// \returns Whether the branch wrote or deleted a tuple of any table since it and \p other split
bool wrote_since_split(Database & db, branch_id_t branch, branch_id_t other);

/// DIFF and MERGE scan the whole table instead of the diverging tuples (for comparisons)
extern bool diff_scans_whole_table;

/// One side of a difference: the version of tuple tid seen in one of two branches
struct DiffEntry {
    tid_t tid;
    const void * data; // nullptr for the in-place version, the tuple data of a VersionedTupleStorage otherwise
    uint32_t side;     // 0: first branch, 1: second branch
};

/// Appends the tuples that differ between two branches: a tuple only in one branch yields one
/// entry, a tuple whose versions differ in the value of a column both branches have yields one entry
/// per branch
void diff_branches(Table & table, branch_id_t a, branch_id_t b, std::vector<DiffEntry> & out);

void destroy_chain(VersionEntry * version_entry);

/// Makes the rows, which the branch inserted, members of no branch, so that no reader sees them: the undo of their inserts (Journal); their tids stay taken
void kill_rows(Table & table, branch_id_t branch, tid_t first, size_t count);

/// Writes the values in place of the tuple, as they were before a write (Journal)
void restore_in_place(Table & table, tid_t tid, Native::Sql::SqlTuple & tuple);

/// The writes a log replays (Wal.hpp), without the checks and actions of keys, whose writes it holds as well. \returns The tid of the inserted tuple
tid_t redo_insert(Table & table, branch_id_t branch, Native::Sql::SqlTuple & tuple);
/// \p reader: of the branch, for the version the update replaces
void redo_update(Table & table, branch_id_t branch, tid_t tid, Native::Sql::SqlTuple & tuple, const BranchReader & reader);
void redo_delete(Table & table, branch_id_t branch, tid_t tid);
/// Appends \p count rows that no branch contains, as kill_rows() leaves them
void redo_dead_rows(Table & table, branch_id_t branch, size_t count);

/// \returns A version with \p tuple_size bytes of tuple data of \p columns columns, counted by live_versions() (for snapshots)
VersionedTupleStorage * allocate_version(size_t tuple_size, uint32_t columns);

std::unique_ptr<Native::Sql::SqlTuple> get_current_master(tid_t tid, Table & table);

template<typename RegisterType>
struct ScanItem {
    const ColumnStorage & column;
    size_t offset;
    RegisterType reg;

    ScanItem(const ColumnStorage & column, size_t offset)
        : column(column)
        , offset(offset)
    { }

    ScanItem(const ScanItem &) = delete;

    // https://stackoverflow.com/a/15730993
    ScanItem(ScanItem && other) noexcept
        : column(other.column)
        , offset(other.offset)
        , reg() // FIXME preserve value
    { }
};

template<typename Consumer, typename... Ts>
inline void produce_current_master(tid_t tid, Consumer consumer, std::tuple<Ts...> & scan_items) {
    std::apply([&tid] (auto &... item) {
        (item.reg.load_from(item.column.at(tid)), ...);
    }, scan_items);
    consumer(scan_items);
}

template<typename Consumer, typename... Ts>
inline void produce(const VersionedTupleStorage * storage, Consumer consumer, std::tuple<Ts...> & scan_items) {
    const uint8_t * tuple_ptr = storage->data;
    std::apply([tuple_ptr] (auto &... item) {
        (item.reg.load_from(tuple_ptr + item.offset), ...);
    }, scan_items);
    consumer(scan_items);
}

template<typename Consumer, typename... Ts>
void produce_latest_tuple(QueryContext & ctx, tid_t tid, Table & table, Consumer consumer, std::tuple<Ts...> & scan_items) {
    branch_id_t branch = ctx.executionContext.branchId;
    if (branch == master_branch_id) {
        produce_current_master(tid, consumer, scan_items);
        return;
    }

    const auto version_entry = get_version_entry(tid, table);
    if (!has_lineage_intersection(ctx, version_entry)) {
        return;
    }
    const void * element = get_latest_chain_element(version_entry, table, ctx);

    if (element == nullptr) {
        return;
    } else if (element == version_entry) { // current master
        produce_current_master(tid, consumer, scan_items);
    } else {
        auto storage = static_cast<const VersionedTupleStorage *>(element);
        produce(storage, consumer, scan_items);
    }
}


template<typename Consumer, typename... Ts>
void produce_earliest_tuple(QueryContext & ctx, tid_t tid, Table & table, Consumer consumer, std::tuple<Ts...> & scan_items) {
    const auto version_entry = get_version_entry(tid, table);
    if (!has_lineage_intersection(ctx, version_entry)) {
        return;
    }
    const void * element = get_earliest_chain_element(version_entry, table, ctx);

    if (element == nullptr) {
        return;
    } else if (element == version_entry) { // current master
        produce_current_master(tid, consumer, scan_items);
    } else {
        auto storage = static_cast<const VersionedTupleStorage *>(element);
        produce(storage, consumer, scan_items);
    }
}


template<typename Consumer, typename... Ts>
void scan_relation_yielding_earliest(QueryContext & ctx, Table & table, Consumer consumer, std::tuple<Ts...> & scan_items) {
    branch_id_t branch = ctx.executionContext.branchId;
    if (branch == master_branch_id) {
        auto size = table._version_mgmt_column.size();
        for (tid_t tid = 0; tid < size; ++tid) {
            produce_earliest_tuple(ctx, tid, table, consumer, scan_items);
        }
    } else {
        auto size = table._version_mgmt_column.size();
        for (tid_t tid = 0; tid < size; ++tid) {
            produce_earliest_tuple(ctx, tid, table, consumer, scan_items);
        }
        size = table._dangling_version_mgmt_column.size();
        for (tid_t tid = 0; tid < size; ++tid) {
            tid_t marked = mark_as_dangling_tid(tid);
            produce_earliest_tuple(ctx, marked, table, consumer, scan_items);
        }
    }
}

template<typename Consumer, typename... Ts>
void scan_relation_yielding_latest(QueryContext & ctx, Table & table, Consumer consumer, std::tuple<Ts...> & scan_items) {
    branch_id_t branch = ctx.executionContext.branchId;
    if (branch == master_branch_id) {
        auto size = table._version_mgmt_column.size();
        for (tid_t tid = 0; tid < size; ++tid) {
            produce_current_master(tid, consumer, scan_items);
        }
    } else {
        auto size = table._version_mgmt_column.size();
        for (tid_t tid = 0; tid < size; ++tid) {
            produce_latest_tuple(ctx, tid, table, consumer, scan_items);
        }
        size = table._dangling_version_mgmt_column.size();
        for (tid_t tid = 0; tid < size; ++tid) {
            tid_t marked = mark_as_dangling_tid(tid);
            produce_latest_tuple(ctx, marked, table, consumer, scan_items);
        }
    }
}
