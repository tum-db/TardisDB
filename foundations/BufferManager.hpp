// Buffer management of the columns (CMake BUFFER_MANAGEMENT) in the style of LeanStore: pages whose swips hold the address of a frame (swizzled) or a page id on the spill file, a cooling stage, and epochs for the reuse of frames

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "codegen/CodeGen.hpp"

class PagedColumn;

namespace Buffer {

/// bytes per page and frame
#ifdef BUFFER_PAGE_SIZE
constexpr size_t pageSize = BUFFER_PAGE_SIZE;
#else
constexpr size_t pageSize = size_t(1) << 16;
#endif
static_assert((pageSize & (pageSize - 1)) == 0, "the page size is a power of two");

using swip_t = uint64_t;

/// \returns Whether the swip holds a page id instead of the address of a frame
inline bool isUnswizzled(swip_t swip) { return (swip & 1) != 0; }

inline swip_t unswizzled(uint64_t pid) { return (pid << 1) | 1; }

inline uint64_t pageIdOf(swip_t swip) { return swip >> 1; }

/// Counters of the buffer manager since it was configured
struct Stats {
    size_t frames = 0;          // the frames of the budget
    size_t overcommitted = 0;   // frames beyond the budget, taken when no frame could be reclaimed in time
    size_t hot = 0, cooling = 0, free = 0;
    uint64_t faults = 0;        // accesses to unswizzled pages
    uint64_t coolingHits = 0;   // of them, pages swizzled back from the cooling stage
    uint64_t reads = 0, writes = 0; // pages read from and written to the spill file
    uint64_t evictions = 0;     // frames reclaimed from the cooling stage
};

/// The frames of all columns and the spill file; the budget is configure()d or TARDISDB_BUFFER_POOL (bytes, suffix K, M or G; default half the memory), the spill file TARDISDB_SPILL_FILE
class Manager {
public:
    static Manager & instance();

    /// Sets the budget and the spill file (empty: an unnamed file in TMPDIR); throws while a column holds frames or pages
    static void configure(size_t poolBytes, const std::string & spillPath = "");

    /// \returns A zeroed, dirty frame for the new page \p page of \p owner, whose swip it swizzles
    uint8_t * allocatePage(PagedColumn & owner, size_t page);

    /// \returns The frame of the page \p page of \p owner, whose swip was unswizzled, after swizzling it
    uint8_t * fault(PagedColumn & owner, size_t page);

    /// Marks the frame that holds \p address as changed, so that it is written before its reuse
    void markDirty(const void * address);

    /// Frees the frames and the page ids of the column (its destruction)
    void release(PagedColumn & owner);

    /// Runs \p change of the directory of \p owner (reallocation) while no page of it is cooled or reclaimed
    template<typename F>
    void changeDirectory(F && change) {
        std::lock_guard<std::mutex> lock(_mutex);
        change();
    }

    Stats stats();

    ~Manager();

private:
    Manager(size_t poolBytes, const std::string & spillPath);

    enum class State : uint8_t { Free, Hot, Cooling, Writing, Loading };

    struct Frame {
        PagedColumn * owner = nullptr;
        size_t page = 0;
        uint64_t pid;   // page id on the spill file, assigned when the page is first cooled; UINT64_MAX before
        uint64_t epoch; // the global epoch when the page was cooled
        State state;    // zero: Free
        std::atomic<bool> dirty;
    };

    /// \returns A frame taken from the free frames, reclaimed from the cooling stage or beyond the budget; unlocks \p lock meanwhile
    uint32_t allocateFrame(std::unique_lock<std::mutex> & lock);

    /// Reclaims frames from the head of the cooling FIFO that no thread may still access; unlocks \p lock to write
    void reclaim(std::unique_lock<std::mutex> & lock);

    /// Unswizzles randomly chosen hot pages into the cooling stage until it holds its share of the frames
    void cool();

    /// \returns The frames the cooling stage holds: a tenth of the budget, at least 8 (a thread cannot reclaim the pages cooled since it last left its epoch)
    size_t coolingTarget() const;

    uint8_t * frameData(uint32_t frame) const { return _pool + size_t(frame) * pageSize; }

    void writePage(uint32_t frame, uint64_t pid);
    void readPage(uint32_t frame, uint64_t pid);

    std::mutex _mutex;
    std::condition_variable _changed; // a frame finished loading or writing
    uint8_t * _pool = nullptr;        // virtual memory for _maxFrames frames, of which the budget is _budgetFrames
    size_t _budgetFrames = 0, _maxFrames = 0, _usedFrames = 0;
    Frame * _frames = nullptr;        // zeroed virtual memory for _maxFrames
    std::vector<uint32_t> _free;
    std::deque<uint32_t> _coolingFifo;
    size_t _coolingCount = 0;
    std::unordered_map<uint64_t, uint32_t> _coolingByPid; // the frames in the cooling stage (also while written)
    std::unordered_set<uint64_t> _loading;                // page ids read meanwhile
    uint64_t _nextPid = 0;
    std::vector<uint64_t> _freePids;
    uint64_t _random = 0x9e3779b97f4a7c15ull;
    int _fd = -1;
    Stats _stats;

    friend class ::PagedColumn;
};

/// Epochs of the threads: a frame cooled in epoch e is reused once every thread that may hold an address of a frame has entered a later epoch
namespace Epoch {

/// \returns The current global epoch
uint64_t current();

/// Starts a new global epoch, after pages were cooled
void advance();

/// \returns The oldest epoch a thread has entered, or UINT64_MAX
uint64_t oldestActive();

/// Keeps the thread in an epoch; nests
class Guard {
public:
    Guard();
    ~Guard();
    Guard(const Guard &) = delete;
    Guard & operator=(const Guard &) = delete;
};

/// Leaves the epoch while the thread waits for the workers of a parallel scan, outside any scan; each morsel enters with a Guard of its own
class Pause {
public:
    Pause();
    ~Pause();
    Pause(const Pause &) = delete;
    Pause & operator=(const Pause &) = delete;
private:
    unsigned _nesting = 0;
};

/// Restores the epoch state of the thread at its end, also when compiled code throws out of a scan; around each call into compiled code
class Scope {
public:
    Scope();
    ~Scope();
    Scope(const Scope &) = delete;
    Scope & operator=(const Scope &) = delete;
private:
    unsigned _nesting, _depth, _scanGuard;
};

/// \returns Whether the thread is in an epoch
bool active();

/// Moves the thread to the current epoch if it is in the outermost scan (called by compiled scans)
void refresh();

/// Moves the thread to the current epoch if only one Guard and no scan keep it there (between pages or rows that share no address)
void refreshOutermost();

/// A compiled scan loop starts and ends (scans nest, e.g. an index join probes per tuple)
void scanBegin();
void scanEnd();

} // end namespace Epoch

/// \returns The address of the value of \p column at the i64 \p tid, compiled: an unswizzled swip calls the buffer manager; the directory must not move meanwhile (Table::capacity())
llvm::Value * genElemPtr(const PagedColumn & column, llvm::Type * elemTy, llvm::Value * tid);

/// Compiles Epoch::scanBegin(), Epoch::scanEnd() and, every 1024 tuples of \p tid, Epoch::refresh()
void genScanBegin();
void genScanEnd();
void genScanRefresh(llvm::Value * tid);

} // end namespace Buffer

/// The values in place of a column in pages of the buffer manager, with the interface of Vector; addresses are valid while the thread stays in its epoch
class PagedColumn {
public:
    explicit PagedColumn(size_t elementSize);
    ~PagedColumn();

    PagedColumn(const PagedColumn &) = delete;
    PagedColumn & operator=(const PagedColumn &) = delete;

    size_t getElementSize() const { return _elementSize; }

    /// values per page, a power of two
    size_t valuesPerPage() const { return size_t(1) << _shift; }
    unsigned pageShift() const { return _shift; }

    size_t size() const { return _count; }
    bool empty() const { return _count == 0; }

    /// Makes room in the directory for \p count values, so that appending up to that many does not move it
    void reserve(size_t count);

    size_t capacity() const { return _directorySize << _shift; }

    /// Appends a value; \returns Its address, writable
    void * reserve_back();

    void push_back(const void * value);

    /// \returns The address of the value, to read
    const void * at(size_t index) const;
    const void * operator[](size_t index) const { return at(index); }

    /// \returns The address of the value, to write: marks its page dirty
    void * mutableAt(size_t index);

    const void * back() const { return at(_count - 1); }
    void * mutableBack() { return mutableAt(_count - 1); }

    /// Copies the values [first, first + count) to \p out
    void copyOut(size_t first, size_t count, uint8_t * out) const;

    /// Overwrites the values [first, first + count) with \p in
    void copyIn(size_t first, size_t count, const uint8_t * in);

    /// \returns The directory, one swip per page, for compiled code
    const std::atomic<Buffer::swip_t> * swips() const { return _swips.get(); }

    /// \returns The number of pages
    size_t pages() const { return (_count + valuesPerPage() - 1) >> _shift; }

private:
    friend class Buffer::Manager;

    uint8_t * frameOf(size_t page) const;

    size_t _elementSize;
    unsigned _shift;
    size_t _count = 0;
    size_t _directorySize = 0;
    std::unique_ptr<std::atomic<Buffer::swip_t>[]> _swips;
};
