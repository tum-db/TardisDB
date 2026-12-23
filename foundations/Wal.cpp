#include "foundations/Wal.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "codegen/CodeGen.hpp"
#include "foundations/Database.hpp"
#include "foundations/Snapshot.hpp"
#include "foundations/version_management.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include "runtime/SqlTuple.hpp"
#include "runtime/SqlValues.hpp"

namespace Wal {

namespace {

const char magic[8] = {'T', 'A', 'R', 'D', 'I', 'S', 'W', 'L'};
constexpr uint32_t formatVersion = 1;
constexpr size_t headerSize = sizeof(magic) + 4 + 8; // magic, format version, generation
constexpr size_t frameSize = 8 + 4;                   // of a record: the length of its payload and its CRC-32C

/// CRC-32C of the payload of a record
uint32_t crc32c(const char * data, size_t size)
{
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = ~0u;
    for (size_t i = 0; i < size; ++i) crc = table[(crc ^ static_cast<uint8_t>(data[i])) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

std::string systemError(const std::string & what)
{
    return what + ": " + std::strerror(errno);
}

std::string path(const std::string & directory, const std::string & name)
{
    return directory + "/" + name;
}

std::string walName(uint64_t generation) { return "wal." + std::to_string(generation); }
std::string snapshotName(uint64_t generation) { return "snapshot." + std::to_string(generation); }

void writeAll(int fd, const char * data, size_t size, const std::string & file)
{
    while (size > 0) {
        const ssize_t n = ::write(fd, data, size);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error(systemError("could not write \"" + file + "\""));
        }
        data += n;
        size -= static_cast<size_t>(n);
    }
}

uint64_t parseSize(const char * text)
{
    char * end = nullptr;
    const double value = std::strtod(text, &end);
    uint64_t factor = 1;
    if (end != nullptr && *end != '\0') {
        switch (*end) {
            case 'k': case 'K': factor = uint64_t(1) << 10; break;
            case 'm': case 'M': factor = uint64_t(1) << 20; break;
            case 'g': case 'G': factor = uint64_t(1) << 30; break;
            default: return uint64_t(1) << 30;
        }
    }
    return value > 0 ? static_cast<uint64_t>(value * static_cast<double>(factor)) : uint64_t(1) << 30;
}

// the records this thread appended, which awaitDurable() waits for
thread_local Log * pendingLog = nullptr;
thread_local uint64_t pendingEnd = 0;
thread_local std::string pendingFailure;

thread_local const StatementScope * outermost = nullptr;
thread_local bool quiet = false;

} // namespace

uint64_t checkpointBytes = [] {
    const char * text = std::getenv("TARDISDB_CHECKPOINT_SIZE");
    return text != nullptr ? parseSize(text) : uint64_t(1) << 30;
}();

//-----------------------------------------------------------------------------
// encoding

void putU8(std::string & out, uint8_t value) { out.push_back(static_cast<char>(value)); }
void putU32(std::string & out, uint32_t value) { out.append(reinterpret_cast<const char *>(&value), sizeof(value)); }
void putU64(std::string & out, uint64_t value) { out.append(reinterpret_cast<const char *>(&value), sizeof(value)); }

void putString(std::string & out, std::string_view value)
{
    putU64(out, value.size());
    out.append(value.data(), value.size());
}

namespace {

template<typename T>
T take(std::string_view & rest)
{
    if (rest.size() < sizeof(T)) throw std::runtime_error("a record of the log ends early");
    T value;
    std::memcpy(&value, rest.data(), sizeof(T));
    rest.remove_prefix(sizeof(T));
    return value;
}

} // namespace

uint8_t Cursor::u8() { return take<uint8_t>(rest); }
uint32_t Cursor::u32() { return take<uint32_t>(rest); }
uint64_t Cursor::u64() { return take<uint64_t>(rest); }

std::string Cursor::string()
{
    const uint64_t n = u64();
    if (rest.size() < n) throw std::runtime_error("a record of the log ends early");
    std::string value(rest.substr(0, n));
    rest.remove_prefix(n);
    return value;
}

std::string record(Record kind, std::initializer_list<std::string_view> strings)
{
    std::string out;
    putU8(out, kind);
    for (auto s : strings) putString(out, s);
    return out;
}

//-----------------------------------------------------------------------------
// the log file

Log::Log(std::string directory, uint64_t generation, int lock, uint64_t end) : _directory(std::move(directory)), _generation(generation), _lock(lock)
{
    openFile(end);
}

Log::~Log()
{
    try {
        flush(_end);
    } catch (const std::exception & e) {
        std::cerr << "the write-ahead log could not be written at its end: " << e.what() << std::endl;
    }
    if (_fd >= 0) ::close(_fd);
    if (_lock >= 0) ::close(_lock);
}

void Log::openFile(uint64_t end)
{
    const std::string file = path(_directory, walName(_generation));
    _fd = ::open(file.c_str(), O_WRONLY | O_CREAT, 0600);
    if (_fd < 0) throw std::runtime_error(systemError("could not open \"" + file + "\""));
    if (end < headerSize) {
        // a new log: its header first
        if (::ftruncate(_fd, 0) != 0) throw std::runtime_error(systemError("could not truncate \"" + file + "\""));
        std::string header(magic, sizeof(magic));
        putU32(header, formatVersion);
        putU64(header, _generation);
        writeAll(_fd, header.data(), header.size(), file);
        end = headerSize;
    } else if (::ftruncate(_fd, static_cast<off_t>(end)) != 0) {
        // the torn end of the last record before a crash
        throw std::runtime_error(systemError("could not truncate \"" + file + "\""));
    }
    if (::lseek(_fd, static_cast<off_t>(end), SEEK_SET) < 0 || ::fdatasync(_fd) != 0) {
        throw std::runtime_error(systemError("could not sync \"" + file + "\""));
    }
    Snapshot::syncDirectory(file);
    _base = _end - std::min(_end, end);
    _end = _durable = _base + end;
}

uint64_t Log::append(const std::string & payload)
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_failure.empty()) throw std::runtime_error("the write-ahead log has failed: " + _failure);
    putU64(_buffer, payload.size());
    putU32(_buffer, crc32c(payload.data(), payload.size()));
    _buffer += payload;
    _end += frameSize + payload.size();
    return _end;
}

void Log::flush(uint64_t end)
{
    std::unique_lock<std::mutex> lock(_mutex);
    while (_durable < end) {
        if (!_failure.empty()) throw std::runtime_error("the write-ahead log has failed: " + _failure);
        if (_flushing) {
            _flushed.wait(lock);
            continue;
        }
        // the leader writes what all threads appended so far and syncs once for them
        _flushing = true;
        std::string data;
        data.swap(_buffer);
        const uint64_t until = _end;
        lock.unlock();
        std::string failure;
        try {
            const std::string file = path(_directory, walName(_generation));
            writeAll(_fd, data.data(), data.size(), file);
            if (::fdatasync(_fd) != 0) throw std::runtime_error(systemError("could not sync \"" + file + "\""));
        } catch (const std::exception & e) {
            failure = e.what();
        }
        lock.lock();
        _flushing = false;
        if (failure.empty()) _durable = until;
        else _failure = failure; // the database holds writes the log lacks: it refuses all others
        _flushed.notify_all();
    }
}

bool Log::failed()
{
    std::lock_guard<std::mutex> lock(_mutex);
    return !_failure.empty();
}

uint64_t Log::size()
{
    std::lock_guard<std::mutex> lock(_mutex);
    return _end - _base;
}

void Log::checkpoint(Database & db)
{
    for (auto & [id, branch] : db._branches) {
        if (branch->transaction) throw std::runtime_error("a checkpoint waits for the end of the open transactions");
    }
    {
        std::unique_lock<std::mutex> lock(_mutex);
        const uint64_t end = _end;
        lock.unlock();
        flush(end);
    }
    // the snapshot of the next generation holds everything the log holds: from its rename on, recovery starts from it
    const uint64_t next = _generation + 1;
    Snapshot::write(db, path(_directory, snapshotName(next)), true);
    std::lock_guard<std::mutex> lock(_mutex);
    const uint64_t previous = _generation;
    ::close(_fd);
    _fd = -1;
    _generation = next;
    openFile(0);
    std::remove(path(_directory, walName(previous)).c_str());
    std::remove(path(_directory, snapshotName(previous)).c_str());
}

//-----------------------------------------------------------------------------
// recovery

namespace {

struct Replay {
    Database & db;
    std::map<branch_id_t, BranchReader> readers; // valid while the branches stay

    Table & table(const std::string & name)
    {
        Table * table = db.getTable(name);
        if (table == nullptr) throw std::runtime_error("the log writes table " + name + ", which does not exist");
        return *table;
    }

    branch_id_t branch(uint32_t id)
    {
        if (db._branches.count(id) == 0) throw std::runtime_error("the log writes branch " + std::to_string(id) + ", which does not exist");
        return id;
    }

    branch_id_t branch(const std::string & name)
    {
        auto it = db._branchMapping.find(name);
        if (it == db._branchMapping.end()) throw std::runtime_error("the log names branch " + name + ", which does not exist");
        return it->second;
    }

    const BranchReader & reader(branch_id_t id)
    {
        auto it = readers.find(id);
        if (it == readers.end()) it = readers.emplace(id, BranchReader(db, id)).first;
        return it->second;
    }

    std::unique_ptr<Native::Sql::SqlTuple> tuple(Cursor & in, Table & table)
    {
        std::vector<Native::Sql::value_op_t> values;
        for (size_t column = 0, columns = table.getColumnCount(); column < columns; ++column) {
            values.push_back(Snapshot::decodeValue(in.rest, table.getCI(column)->type, table.getColumn(column).getElementSize()));
        }
        return std::make_unique<Native::Sql::SqlTuple>(std::move(values));
    }

    void writes(Cursor & in)
    {
        std::vector<Table *> tables(in.u32());
        for (auto & t : tables) t = &table(in.string());
        for (uint64_t ops = in.u64(); ops > 0; --ops) {
            const uint8_t op = in.u8();
            const uint32_t index = in.u32();
            if (index >= tables.size()) throw std::runtime_error("an operation of the log on no table");
            Table & t = *tables[index];
            const branch_id_t b = branch(in.u32());
            const tid_t tid = in.u64();
            switch (op) {
                case Insert: {
                    if (tid != t._version_mgmt_column.size()) throw std::runtime_error("the log inserts a tuple out of order");
                    auto values = tuple(in, t);
                    redo_insert(t, b, *values);
                    break;
                }
                case Update: {
                    if (tid >= t._version_mgmt_column.size()) throw std::runtime_error("the log updates a tuple that does not exist");
                    auto values = tuple(in, t);
                    redo_update(t, b, tid, *values, reader(b));
                    break;
                }
                case Delete:
                    if (tid >= t._version_mgmt_column.size()) throw std::runtime_error("the log deletes a tuple that does not exist");
                    redo_delete(t, b, tid);
                    break;
                case DeadRows: {
                    if (tid != t._version_mgmt_column.size()) throw std::runtime_error("the log adds rows out of order");
                    redo_dead_rows(t, b, in.u64());
                    break;
                }
                default:
                    throw std::runtime_error("an unknown operation in the log");
            }
        }
    }
};

/// Replays the records of the log file onto the database. \returns The end of its last complete record, 0 if the file does not exist
uint64_t replay(Database & db, const std::string & file, uint64_t generation)
{
    std::ifstream in(file, std::ios::binary);
    if (!in) return 0;
    char header[headerSize];
    if (!in.read(header, headerSize)) return 0; // torn before its header was complete: empty
    std::string_view head(header, headerSize);
    if (head.substr(0, sizeof(magic)) != std::string_view(magic, sizeof(magic))) throw std::runtime_error("\"" + file + "\" is no write-ahead log");
    head.remove_prefix(sizeof(magic));
    if (take<uint32_t>(head) != formatVersion) throw std::runtime_error("\"" + file + "\" has another format version");
    if (take<uint64_t>(head) != generation) throw std::runtime_error("\"" + file + "\" has another generation than its name");

    // the complete records: a crash may have torn the last one
    std::vector<std::string> payloads;
    uint64_t end = headerSize;
    in.seekg(0, std::ios::end);
    const uint64_t size = static_cast<uint64_t>(in.tellg());
    in.seekg(static_cast<std::streamoff>(headerSize));
    for (;;) {
        char frame[frameSize];
        if (!in.read(frame, sizeof(frame))) break;
        uint64_t length;
        uint32_t crc;
        std::memcpy(&length, frame, 8);
        std::memcpy(&crc, frame + 8, 4);
        if (length == 0 || length > size - end - frameSize) break; // a length the crash left half written
        std::string payload(length, '\0');
        if (!in.read(payload.data(), static_cast<std::streamsize>(length)) || crc32c(payload.data(), payload.size()) != crc) break;
        payloads.push_back(std::move(payload));
        end += frameSize + length;
    }

    ModuleGen moduleGen("ReplayModule");
    Replay state{db, {}};
    // the replayed statements report nothing (Created Branch ...)
    struct Silence {
        std::streambuf * previous = std::cout.rdbuf(nullptr);
        ~Silence() { std::cout.rdbuf(previous); std::cout.clear(); }
    } silence;
    auto isFollowUpFailed = [&](size_t i) { return i < payloads.size() && payloads[i].size() == 1 && static_cast<uint8_t>(payloads[i][0]) == FollowUpFailed; };
    for (size_t i = 0; i < payloads.size(); ++i) {
        Cursor cursor{payloads[i]};
        const uint8_t kind = cursor.u8();
        if (kind != Writes) state.readers.clear();
        switch (kind) {
            case Writes:
                state.writes(cursor);
                break;
            case Statement: {
                const std::string branch = cursor.string();
                const bool eager = cursor.u8() != 0;
                const std::string text = cursor.string();
                const std::string previous = QueryCompiler::getSetting("alter_column_type");
                QueryCompiler::setSetting("alter_column_type", eager ? "eager" : "lazy");
                std::string failure;
                try {
                    QueryCompiler::execute(text, db, branch, [](Native::Sql::SqlTuple *) { }, nullptr, nullptr);
                } catch (const std::exception & e) {
                    failure = e.what();
                }
                QueryCompiler::setSetting("alter_column_type", previous);
                // a statement whose follow-ups failed when it ran fails again: FollowUpFailed tells, unless the log ends first
                if (isFollowUpFailed(i + 1)) {
                    if (failure.empty()) throw std::runtime_error("the replay of \"" + text + "\" succeeded, which failed when it ran");
                    ++i;
                } else if (!failure.empty() && i + 1 < payloads.size()) {
                    throw std::runtime_error("the replay of \"" + text + "\" failed: " + failure);
                }
                break;
            }
            case Begin: {
                const std::string snapshot = cursor.string();
                const branch_id_t parent = state.branch(cursor.string());
                const branch_id_t branch = db.createBranch(snapshot, parent);
                db._branches.at(branch)->transaction = true;
                break;
            }
            case Commit: {
                const branch_id_t snapshot = state.branch(cursor.string());
                merge_branch(db, snapshot, db._branches.at(snapshot)->parent_id, MergePolicy::FirstCommitterWins);
                drop_branches(db, {snapshot});
                break;
            }
            case Rollback:
                drop_branches(db, {state.branch(cursor.string())});
                break;
            default:
                throw std::runtime_error("an unknown record in the log");
        }
        if (kind != Statement && !cursor.rest.empty()) throw std::runtime_error("a record of the log is longer than its contents");
    }
    if (!payloads.empty()) std::cerr << "replayed " << payloads.size() << " records of the write-ahead log" << std::endl;
    if (size > end) std::cerr << "discarded the last " << (size - end) << " bytes of the write-ahead log, an incomplete record" << std::endl;
    return end;
}

/// \returns Whether the name is \p prefix followed by digits, with their value
std::optional<uint64_t> generationOf(const std::string & name, const std::string & prefix)
{
    if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) return std::nullopt;
    const std::string digits = name.substr(prefix.size());
    if (!std::all_of(digits.begin(), digits.end(), ::isdigit) || digits.size() > 18) return std::nullopt;
    return std::stoull(digits);
}

} // namespace

std::unique_ptr<Database> open(const std::string & directory)
{
    if (::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST) throw std::runtime_error(systemError("could not create \"" + directory + "\""));
    const std::string lockFile = path(directory, "lock");
    const int lock = ::open(lockFile.c_str(), O_RDWR | O_CREAT, 0600);
    if (lock < 0) throw std::runtime_error(systemError("could not open \"" + lockFile + "\""));
    if (::flock(lock, LOCK_EX | LOCK_NB) != 0) {
        ::close(lock);
        throw std::runtime_error("the data directory \"" + directory + "\" is in use by another process");
    }
    try {
        std::vector<uint64_t> snapshots, logs;
        DIR * dir = ::opendir(directory.c_str());
        if (dir == nullptr) throw std::runtime_error(systemError("could not read \"" + directory + "\""));
        std::vector<std::string> temporaries;
        while (dirent * entry = ::readdir(dir)) {
            const std::string name = entry->d_name;
            if (auto g = generationOf(name, "snapshot.")) snapshots.push_back(*g);
            else if (auto g = generationOf(name, "wal.")) logs.push_back(*g);
            else if (name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) temporaries.push_back(name);
        }
        ::closedir(dir);
        for (auto & name : temporaries) std::remove(path(directory, name).c_str()); // of checkpoints a crash interrupted
        const uint64_t generation = snapshots.empty() ? 0 : *std::max_element(snapshots.begin(), snapshots.end());
        for (uint64_t g : logs) {
            if (g > generation) {
                throw std::runtime_error("the data directory \"" + directory + "\" holds " + walName(g) + " without " + snapshotName(g));
            }
        }

        std::unique_ptr<Database> db = snapshots.empty() ? std::make_unique<Database>() : Snapshot::load(path(directory, snapshotName(generation)));
        const uint64_t end = replay(*db, path(directory, walName(generation)), generation);

        // the transactions that did not end lose their writes, as their drop records for later recoveries
        std::vector<std::string> losers;
        for (auto & [id, branch] : db->_branches) {
            if (branch->transaction) losers.push_back(branch->name);
        }
        std::sort(losers.begin(), losers.end());
        for (auto & name : losers) drop_branches(*db, {db->_branchMapping.at(name)});

        db->_wal = std::make_unique<Log>(directory, generation, lock, end);
        uint64_t appended = 0;
        for (auto & name : losers) appended = db->_wal->append(record(Rollback, {name}));
        db->_wal->flush(appended);
        if (!losers.empty()) std::cerr << "rolled back " << losers.size() << " transaction" << (losers.size() > 1 ? "s" : "") << " that did not end" << std::endl;
        for (uint64_t g : snapshots) {
            if (g != generation) std::remove(path(directory, snapshotName(g)).c_str());
        }
        for (uint64_t g : logs) {
            if (g != generation) std::remove(path(directory, walName(g)).c_str());
        }
        return db;
    } catch (...) {
        ::close(lock);
        throw;
    }
}

void replace(Database & from, Database & to)
{
    if (from._wal == nullptr) return;
    to._wal = std::move(from._wal);
    std::unique_lock<SharedLatch> catalog(to._catalogLatch);
    to._wal->checkpoint(to);
}

void append(Database & db, const std::string & payload)
{
    if (db._wal == nullptr) return;
    try {
        const uint64_t end = db._wal->append(payload);
        pendingLog = db._wal.get();
        pendingEnd = std::max(pendingEnd, end);
    } catch (const std::exception & e) {
        pendingFailure = e.what();
    }
}

void forgetPending()
{
    pendingLog = nullptr;
    pendingEnd = 0;
}

void awaitDurable()
{
    if (!pendingFailure.empty()) {
        const std::string failure = std::exchange(pendingFailure, std::string());
        pendingLog = nullptr;
        pendingEnd = 0;
        throw std::runtime_error(failure);
    }
    if (pendingLog == nullptr) return;
    Log * log = std::exchange(pendingLog, nullptr);
    const uint64_t end = std::exchange(pendingEnd, 0);
    log->flush(end);
}

//-----------------------------------------------------------------------------
// statements

StatementScope::StatementScope(const std::string & text, const std::string & branch) : text(text), branch(branch), _previous(outermost)
{
    if (outermost == nullptr) outermost = this;
}

StatementScope::~StatementScope()
{
    if (outermost == this) outermost = _previous;
}

const StatementScope * StatementScope::current()
{
    return quiet ? nullptr : outermost;
}

StatementScope::Quiet::Quiet() : _previous(quiet)
{
    quiet = true;
}

StatementScope::Quiet::~Quiet()
{
    quiet = _previous;
}

bool recordsRows()
{
    return !quiet;
}

} // end namespace Wal
