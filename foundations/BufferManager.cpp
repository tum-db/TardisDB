#include "foundations/BufferManager.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <thread>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "codegen/LLVMCompat.hpp"

namespace Buffer {

//-----------------------------------------------------------------------------
// Epoch

namespace Epoch {

namespace {

constexpr uint64_t idle = UINT64_MAX;
constexpr size_t maxSlots = 1024;

struct alignas(64) Slot {
    std::atomic<uint64_t> epoch{idle};
    std::atomic<bool> used{false};
};

Slot slots[maxSlots];
std::atomic<size_t> slotCount{0}; // slots [0, slotCount) may be used
std::atomic<uint64_t> global{1};

struct ThreadState {
    int slot = -1;
    unsigned nesting = 0; // Guards
    unsigned depth = 0;   // compiled scan loops
    unsigned scanGuard = 0; // the depth of the scan that entered the epoch, or 0

    Slot & mine() {
        if (slot < 0) {
            for (size_t i = 0; i < maxSlots; ++i) {
                bool expected = false;
                if (!slots[i].used.load(std::memory_order_relaxed) && slots[i].used.compare_exchange_strong(expected, true)) {
                    slot = int(i);
                    size_t count = slotCount.load();
                    while (count < i + 1 && !slotCount.compare_exchange_weak(count, i + 1)) { }
                    break;
                }
            }
            if (slot < 0) throw std::runtime_error("more threads than epoch slots of the buffer manager");
        }
        return slots[slot];
    }

    ~ThreadState() {
        if (slot >= 0) {
            slots[slot].epoch.store(idle);
            slots[slot].used.store(false);
        }
    }
};

thread_local ThreadState state;

void enter(Slot & slot) {
    slot.epoch.store(global.load(std::memory_order_acquire), std::memory_order_seq_cst);
    // the swips the thread loads from now on are loaded after it published its epoch
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

} // end anonymous namespace

uint64_t current() { return global.load(std::memory_order_acquire); }

void advance() { global.fetch_add(1, std::memory_order_acq_rel); }

uint64_t oldestActive()
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    uint64_t oldest = idle;
    for (size_t i = 0, n = slotCount.load(); i < n; ++i) {
        oldest = std::min(oldest, slots[i].epoch.load(std::memory_order_acquire));
    }
    return oldest;
}

Guard::Guard()
{
    if (state.nesting++ == 0) {
        state.depth = 0;
        state.scanGuard = 0;
        enter(state.mine());
    }
}

Guard::~Guard()
{
    if (--state.nesting == 0) {
        state.depth = 0;
        state.scanGuard = 0;
        state.mine().epoch.store(idle, std::memory_order_release);
    }
}

Pause::Pause()
{
    if (state.nesting > 0 && state.depth == 0) {
        _nesting = state.nesting;
        state.nesting = 0;
        state.mine().epoch.store(idle, std::memory_order_release);
    }
}

Pause::~Pause()
{
    if (_nesting > 0) {
        state.nesting = _nesting;
        state.depth = 0;
        enter(state.mine());
    }
}

Scope::Scope() :
        _nesting(state.nesting), _depth(state.depth), _scanGuard(state.scanGuard)
{ }

Scope::~Scope()
{
    if (state.nesting == _nesting && state.depth == _depth && state.scanGuard == _scanGuard) return;
    state.nesting = _nesting;
    state.depth = _depth;
    state.scanGuard = _scanGuard;
    if (_nesting == 0) state.mine().epoch.store(idle, std::memory_order_release);
}

bool active() { return state.nesting > 0; }

void refresh()
{
    if (state.nesting > 0 && state.depth <= 1) enter(state.mine());
}

void refreshOutermost()
{
    if (state.nesting == 1 && state.depth == 0) enter(state.mine());
}

void scanBegin()
{
    ++state.depth;
    // compiled code run outside a statement (and its Guard): the outermost scan keeps the thread in an epoch
    if (state.nesting == 0) {
        state.nesting = 1;
        state.scanGuard = state.depth;
        enter(state.mine());
    }
}

void scanEnd()
{
    if (state.depth == 0) return;
    if (state.scanGuard == state.depth) {
        state.scanGuard = 0;
        state.nesting = 0;
        state.mine().epoch.store(idle, std::memory_order_release);
    }
    --state.depth;
}

} // end namespace Epoch

//-----------------------------------------------------------------------------
// Manager

namespace {

struct Config {
    bool set = false;
    size_t poolBytes = 0;
    std::string spillPath;
};

Config config;
std::mutex instanceMutex;
std::atomic<Manager *> instancePtr{nullptr};

size_t parseBytes(const char * text)
{
    char * end = nullptr;
    double value = std::strtod(text, &end);
    switch (end != nullptr ? *end : '\0') {
        case 'k': case 'K': value *= 1024.0; break;
        case 'm': case 'M': value *= 1024.0 * 1024.0; break;
        case 'g': case 'G': value *= 1024.0 * 1024.0 * 1024.0; break;
        default: break;
    }
    return size_t(value);
}

size_t defaultPoolBytes()
{
    if (const char * env = std::getenv("TARDISDB_BUFFER_POOL")) return parseBytes(env);
    // half of the memory
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGE_SIZE);
    return pages > 0 && page > 0 ? size_t(pages) * size_t(page) / 2 : (size_t(1) << 32);
}

int openSpillFile(const std::string & requested)
{
    std::string path = requested;
    if (path.empty()) {
        if (const char * env = std::getenv("TARDISDB_SPILL_FILE")) path = env;
    }
    int fd = -1;
    if (path.empty()) {
        const char * dir = std::getenv("TMPDIR");
        std::string pattern = std::string(dir != nullptr ? dir : "/tmp") + "/tardisdb-spill-XXXXXX";
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        fd = mkstemp(name.data());
        if (fd < 0) throw std::runtime_error("cannot create the spill file in " + pattern + ": " + std::strerror(errno));
        unlink(name.data()); // removed with the process
        // direct I/O where the file system supports it (not tmpfs)
        int flags = fcntl(fd, F_GETFL);
        if (flags >= 0) fcntl(fd, F_SETFL, flags | O_DIRECT);
        return fd;
    }
    fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0600);
    if (fd < 0 && errno == EINVAL) fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) throw std::runtime_error("cannot open the spill file " + path + ": " + std::strerror(errno));
    return fd;
}

} // end anonymous namespace

Manager & Manager::instance()
{
    Manager * manager = instancePtr.load(std::memory_order_acquire);
    if (manager != nullptr) return *manager;
    std::lock_guard<std::mutex> lock(instanceMutex);
    manager = instancePtr.load();
    if (manager == nullptr) {
        manager = new Manager(config.set ? config.poolBytes : defaultPoolBytes(), config.spillPath);
        instancePtr.store(manager, std::memory_order_release);
    }
    return *manager;
}

void Manager::configure(size_t poolBytes, const std::string & spillPath)
{
    std::lock_guard<std::mutex> lock(instanceMutex);
    Manager * manager = instancePtr.load();
    if (manager != nullptr) {
        std::lock_guard<std::mutex> frames(manager->_mutex);
        if (manager->_usedFrames != manager->_free.size() || manager->_nextPid != manager->_freePids.size()) {
            throw std::logic_error("the buffer pool is configured while columns hold frames");
        }
    }
    config.set = true;
    config.poolBytes = poolBytes;
    config.spillPath = spillPath;
    // columns without frames keep no reference to the manager, which is recreated on the next use
    instancePtr.store(nullptr);
    delete manager;
}

Manager::Manager(size_t poolBytes, const std::string & spillPath)
{
    _budgetFrames = std::max<size_t>(poolBytes / pageSize, 16);
    // room for frames beyond the budget, taken when no thread leaves the epoch in which pages were cooled
    _maxFrames = _budgetFrames + std::max<size_t>(_budgetFrames / 4, 256);
    void * pool = mmap(nullptr, _maxFrames * pageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (pool == MAP_FAILED) throw std::runtime_error(std::string("cannot reserve the buffer pool: ") + std::strerror(errno));
    _pool = static_cast<uint8_t *>(pool);
    // zeroed pages are free frames, touched only once used
    void * frames = mmap(nullptr, _maxFrames * sizeof(Frame), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (frames == MAP_FAILED) throw std::runtime_error(std::string("cannot reserve the frames of the buffer pool: ") + std::strerror(errno));
    _frames = static_cast<Frame *>(frames);
    _fd = openSpillFile(spillPath);
    _stats.frames = _budgetFrames;
    // TARDISDB_BUFFER_STATS=1 prints the counters when the process ends
    static std::once_flag statsAtExit;
    if (std::getenv("TARDISDB_BUFFER_STATS") != nullptr) {
        std::call_once(statsAtExit, [] {
            std::atexit([] {
                Manager * manager = instancePtr.load();
                if (manager == nullptr) return;
                const Stats s = manager->stats();
                std::fprintf(stderr, "buffer: %zu frames of %zu KiB (%zu beyond the budget), %zu hot, %zu cooling, %zu free; "
                             "%llu faults (%llu from the cooling stage), %llu reads, %llu writes, %llu evictions\n",
                             s.frames, pageSize / 1024, s.overcommitted, s.hot, s.cooling, s.free,
                             (unsigned long long) s.faults, (unsigned long long) s.coolingHits, (unsigned long long) s.reads,
                             (unsigned long long) s.writes, (unsigned long long) s.evictions);
            });
        });
    }
}

Manager::~Manager()
{
    if (_pool != nullptr) munmap(_pool, _maxFrames * pageSize);
    if (_frames != nullptr) munmap(_frames, _maxFrames * sizeof(Frame));
    if (_fd >= 0) close(_fd);
}

size_t Manager::coolingTarget() const
{
    return std::min(std::max<size_t>(_budgetFrames / 10, 8), _budgetFrames / 2);
}

uint32_t Manager::allocateFrame(std::unique_lock<std::mutex> & lock)
{
    const size_t coolingTarget = this->coolingTarget();
    for (unsigned attempt = 0;; ++attempt) {
        uint32_t frame = UINT32_MAX;
        if (!_free.empty()) {
            frame = _free.back();
            _free.pop_back();
        } else if (_usedFrames < _budgetFrames) {
            frame = uint32_t(_usedFrames++);
        }
        if (frame != UINT32_MAX) {
            // cool pages ahead of time, so that threads have left the epoch of the coolest ones when frames run out
            if (_free.size() + (_budgetFrames - std::min(_usedFrames, _budgetFrames)) < coolingTarget && _coolingCount < coolingTarget) {
                cool();
            }
            return frame;
        }
        reclaim(lock);
        if (!_free.empty()) continue;
        if (_coolingCount < coolingTarget) cool();
        reclaim(lock);
        if (!_free.empty()) continue;
        if (attempt >= 200) {
            // no thread leaves its epoch, e.g. the thread itself in a nested scan: exceed the budget
            if (_usedFrames < _maxFrames) {
                _stats.overcommitted += 1;
                return uint32_t(_usedFrames++);
            }
            throw std::runtime_error("the buffer pool is exhausted");
        }
        lock.unlock();
        if (attempt < 100) {
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
        lock.lock();
    }
}

void Manager::cool()
{
    const size_t target = coolingTarget();
    if (_usedFrames == 0) return;
    for (size_t tries = 0; _coolingCount < target && tries < 4 * target + 64; ++tries) {
        _random ^= _random << 13;
        _random ^= _random >> 7;
        _random ^= _random << 17;
        const uint32_t f = uint32_t(_random % _usedFrames);
        Frame & frame = _frames[f];
        if (frame.state != State::Hot) continue;
        if (frame.pid == UINT64_MAX) {
            if (!_freePids.empty()) {
                frame.pid = _freePids.back();
                _freePids.pop_back();
            } else {
                frame.pid = _nextPid++;
            }
        }
        frame.owner->_swips[frame.page].store(unswizzled(frame.pid), std::memory_order_seq_cst);
        frame.state = State::Cooling;
        frame.epoch = Epoch::current();
        _coolingFifo.push_back(f);
        _coolingByPid[frame.pid] = f;
        _coolingCount += 1;
    }
    // threads that enter from now on find the cooled pages unswizzled
    Epoch::advance();
}

void Manager::reclaim(std::unique_lock<std::mutex> & lock)
{
    while (!_coolingFifo.empty()) {
        const uint32_t f = _coolingFifo.front();
        Frame & frame = _frames[f];
        // swizzled back, or reclaimed through an earlier entry of the same frame
        if (frame.state != State::Cooling) {
            _coolingFifo.pop_front();
            continue;
        }
        if (frame.epoch >= Epoch::oldestActive()) break;
        _coolingFifo.pop_front();
        if (frame.dirty.load(std::memory_order_acquire)) {
            frame.state = State::Writing;
            frame.dirty.store(false, std::memory_order_release);
            const uint64_t pid = frame.pid;
            lock.unlock();
            writePage(f, pid);
            lock.lock();
            _stats.writes += 1;
            _changed.notify_all();
            if (frame.state != State::Writing) continue; // swizzled back meanwhile
        }
        _coolingByPid.erase(frame.pid);
        _coolingCount -= 1;
        frame.state = State::Free;
        frame.owner = nullptr;
        _free.push_back(f);
        _stats.evictions += 1;
    }
}

uint8_t * Manager::allocatePage(PagedColumn & owner, size_t page)
{
    std::unique_lock<std::mutex> lock(_mutex);
    const uint32_t f = allocateFrame(lock);
    Frame & frame = _frames[f];
    frame.state = State::Loading; // not cooled while zeroed
    frame.owner = &owner;
    frame.page = page;
    frame.pid = UINT64_MAX;
    frame.dirty.store(true, std::memory_order_relaxed);
    lock.unlock();
    uint8_t * data = frameData(f);
    std::memset(data, 0, pageSize);
    lock.lock();
    frame.state = State::Hot;
    owner._swips[page].store(reinterpret_cast<swip_t>(data), std::memory_order_release);
    return data;
}

uint8_t * Manager::fault(PagedColumn & owner, size_t page)
{
    std::unique_lock<std::mutex> lock(_mutex);
    uint64_t pid;
    for (;;) {
        const swip_t swip = owner._swips[page].load(std::memory_order_acquire);
        if (!isUnswizzled(swip)) return reinterpret_cast<uint8_t *>(swip);
        pid = pageIdOf(swip);
        auto cooling = _coolingByPid.find(pid);
        if (cooling != _coolingByPid.end()) {
            const uint32_t f = cooling->second;
            _coolingByPid.erase(cooling);
            _coolingCount -= 1;
            _frames[f].state = State::Hot; // a write in flight completes, and the frame stays
            _stats.faults += 1;
            _stats.coolingHits += 1;
            owner._swips[page].store(reinterpret_cast<swip_t>(frameData(f)), std::memory_order_release);
            return frameData(f);
        }
        if (_loading.count(pid) == 0) break;
        _changed.wait(lock);
    }
    _stats.faults += 1;
    _loading.insert(pid);
    uint32_t f;
    try {
        f = allocateFrame(lock);
    } catch (...) {
        _loading.erase(pid);
        _changed.notify_all();
        throw;
    }
    Frame & frame = _frames[f];
    frame.state = State::Loading;
    frame.owner = &owner;
    frame.page = page;
    frame.pid = pid;
    frame.dirty.store(false, std::memory_order_relaxed);
    lock.unlock();
    readPage(f, pid);
    lock.lock();
    _stats.reads += 1;
    frame.state = State::Hot;
    owner._swips[page].store(reinterpret_cast<swip_t>(frameData(f)), std::memory_order_release);
    _loading.erase(pid);
    _changed.notify_all();
    return frameData(f);
}

void Manager::markDirty(const void * address)
{
    const size_t f = size_t(static_cast<const uint8_t *>(address) - _pool) / pageSize;
    _frames[f].dirty.store(true, std::memory_order_relaxed);
}

void Manager::release(PagedColumn & owner)
{
    std::unique_lock<std::mutex> lock(_mutex);
    // frames of the column written by a reclaiming thread
    for (;;) {
        bool busy = false;
        for (size_t f = 0; f < _usedFrames && !busy; ++f) {
            busy = _frames[f].owner == &owner && (_frames[f].state == State::Writing || _frames[f].state == State::Loading);
        }
        if (!busy) break;
        _changed.wait(lock);
    }
    // the page ids, through the swips: a page has a page id once it was cooled
    for (size_t page = 0, pages = owner._directorySize; page < pages; ++page) {
        const swip_t swip = owner._swips[page].load();
        if (swip == 0) continue;
        if (isUnswizzled(swip)) {
            _freePids.push_back(pageIdOf(swip));
        } else {
            const uint64_t pid = _frames[size_t(reinterpret_cast<uint8_t *>(swip) - _pool) / pageSize].pid;
            if (pid != UINT64_MAX) _freePids.push_back(pid);
        }
    }
    for (size_t f = 0; f < _usedFrames; ++f) {
        Frame & frame = _frames[f];
        if (frame.owner != &owner || frame.state == State::Free) continue;
        if (frame.state == State::Cooling) {
            _coolingByPid.erase(frame.pid);
            _coolingCount -= 1;
        }
        frame.state = State::Free;
        frame.owner = nullptr;
        frame.pid = UINT64_MAX;
        frame.dirty.store(false, std::memory_order_relaxed);
        _free.push_back(uint32_t(f));
    }
}

void Manager::writePage(uint32_t frame, uint64_t pid)
{
    const uint8_t * data = frameData(frame);
    size_t done = 0;
    while (done < pageSize) {
        const ssize_t n = pwrite(_fd, data + done, pageSize - done, off_t(pid * pageSize + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error(std::string("cannot write to the spill file: ") + std::strerror(errno));
        done += size_t(n);
    }
}

void Manager::readPage(uint32_t frame, uint64_t pid)
{
    uint8_t * data = frameData(frame);
    size_t done = 0;
    while (done < pageSize) {
        const ssize_t n = pread(_fd, data + done, pageSize - done, off_t(pid * pageSize + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error(std::string("cannot read from the spill file: ") + std::strerror(errno));
        done += size_t(n);
    }
}

Stats Manager::stats()
{
    std::lock_guard<std::mutex> lock(_mutex);
    Stats stats = _stats;
    stats.cooling = _coolingCount;
    stats.free = _free.size() + (_budgetFrames - std::min(_usedFrames, _budgetFrames));
    for (size_t f = 0; f < _usedFrames; ++f) {
        if (_frames[f].state == State::Hot) stats.hot += 1;
    }
    return stats;
}

//-----------------------------------------------------------------------------
// Code generation

namespace {

void * bm_fault(PagedColumn * column, size_t page)
{
    return Manager::instance().fault(*column, page);
}

void bm_scan_begin() { Epoch::scanBegin(); }
void bm_scan_end() { Epoch::scanEnd(); }
void bm_refresh() { Epoch::refresh(); }

llvm::Function * mapFunction(const char * name, llvm::FunctionType * type, void * address)
{
    auto & moduleGen = getThreadLocalCodeGen().getCurrentModuleGen();
    llvm::Function * function = LLVMCompat::getOrInsertFunction(moduleGen.getModule(), name, type);
    moduleGen.addFunctionMapping(function, address);
    return function;
}

} // end anonymous namespace

llvm::Value * genElemPtr(const PagedColumn & column, llvm::Type * elemTy, llvm::Value * tid)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();
    llvm::Type * i64Ty = llvm::Type::getInt64Ty(context);

    llvm::Value * page = codeGen->CreateLShr(tid, column.pageShift());
    llvm::Value * slot = codeGen->CreateAnd(tid, uint64_t(column.valuesPerPage() - 1));
    // the directory does not move while the query runs; the buffer manager may swizzle and unswizzle meanwhile
    llvm::Value * swips = codeGen->CreateIntToPtr(cg_size_t(reinterpret_cast<uintptr_t>(column.swips())).getValue(), llvm::PointerType::getUnqual(i64Ty));
    llvm::Value * swip = LLVMCompat::makeMonotonic(codeGen->CreateLoad(i64Ty, codeGen->CreateGEP(i64Ty, swips, page)), sizeof(swip_t));
    llvm::Value * unswizzled = codeGen->CreateICmpNE(codeGen->CreateAnd(swip, uint64_t(1)), llvm::ConstantInt::get(i64Ty, 0));

    IfGen cold(codeGen.getCurrentFunctionGen(), unswizzled, {{"frame", swip}});
    {
        llvm::Function * fault = mapFunction("bm_fault", llvm::TypeBuilder<void * (void *, size_t), false>::get(context), (void *) &bm_fault);
        llvm::Value * frame = codeGen->CreateCall(fault, {cg_ptr8_t::fromRawPointer(const_cast<PagedColumn *>(&column)).getValue(), page});
        cold.setVar(0, codeGen->CreatePtrToInt(frame, i64Ty));
    }
    cold.EndIf();

    llvm::Value * values = codeGen->CreateIntToPtr(cold.getResult(0), llvm::PointerType::getUnqual(elemTy));
    return codeGen->CreateGEP(elemTy, values, slot);
}

void genScanBegin()
{
    auto & context = getThreadLocalCodeGen().getLLVMContext();
    getThreadLocalCodeGen()->CreateCall(mapFunction("bm_scan_begin", llvm::TypeBuilder<void (), false>::get(context), (void *) &bm_scan_begin), {});
}

void genScanEnd()
{
    auto & context = getThreadLocalCodeGen().getLLVMContext();
    getThreadLocalCodeGen()->CreateCall(mapFunction("bm_scan_end", llvm::TypeBuilder<void (), false>::get(context), (void *) &bm_scan_end), {});
}

void genScanRefresh(llvm::Value * tid)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();
    llvm::Type * i64Ty = llvm::Type::getInt64Ty(context);
    llvm::Value * due = codeGen->CreateICmpEQ(codeGen->CreateAnd(tid, uint64_t(1023)), llvm::ConstantInt::get(i64Ty, 0));
    IfGen refresh(due);
    {
        codeGen->CreateCall(mapFunction("bm_refresh", llvm::TypeBuilder<void (), false>::get(context), (void *) &bm_refresh), {});
    }
    refresh.EndIf();
}

} // end namespace Buffer

//-----------------------------------------------------------------------------
// PagedColumn

PagedColumn::PagedColumn(size_t elementSize) :
        _elementSize(std::max<size_t>(elementSize, 1))
{
    if (_elementSize > Buffer::pageSize) throw std::invalid_argument("a value is larger than a page of the buffer manager");
    _shift = 0;
    while ((size_t(2) << _shift) * _elementSize <= Buffer::pageSize) ++_shift;
}

PagedColumn::~PagedColumn()
{
    if (_directorySize > 0) Buffer::Manager::instance().release(*this);
}

void PagedColumn::reserve(size_t count)
{
    const size_t pages = (count + valuesPerPage() - 1) >> _shift;
    if (pages <= _directorySize) return;
    auto directory = std::make_unique<std::atomic<Buffer::swip_t>[]>(pages);
    for (size_t page = 0; page < pages; ++page) directory[page].store(0, std::memory_order_relaxed);
    // the buffer manager unswizzles the pages of the column through the directory
    Buffer::Manager::instance().changeDirectory([&] {
        for (size_t page = 0; page < _directorySize; ++page) directory[page].store(_swips[page].load(std::memory_order_relaxed), std::memory_order_relaxed);
        _swips.swap(directory);
        _directorySize = pages;
    });
}

void * PagedColumn::reserve_back()
{
    const size_t index = _count;
    const size_t page = index >> _shift;
    if (page >= _directorySize) reserve(std::max(2 * capacity(), index + 1));
    _count += 1;
    // the caller keeps the address valid in its own epoch
    Buffer::Epoch::Guard epoch;
    if ((index & (valuesPerPage() - 1)) == 0) return Buffer::Manager::instance().allocatePage(*this, page);
    return mutableAt(index);
}

void PagedColumn::push_back(const void * value)
{
    Buffer::Epoch::Guard epoch;
    std::memcpy(reserve_back(), value, _elementSize);
}

uint8_t * PagedColumn::frameOf(size_t page) const
{
    const Buffer::swip_t swip = _swips[page].load(std::memory_order_acquire);
    if (Buffer::isUnswizzled(swip)) return Buffer::Manager::instance().fault(const_cast<PagedColumn &>(*this), page);
    return reinterpret_cast<uint8_t *>(swip);
}

const void * PagedColumn::at(size_t index) const
{
    return frameOf(index >> _shift) + (index & (valuesPerPage() - 1)) * _elementSize;
}

void * PagedColumn::mutableAt(size_t index)
{
    uint8_t * address = frameOf(index >> _shift) + (index & (valuesPerPage() - 1)) * _elementSize;
    Buffer::Manager::instance().markDirty(address);
    return address;
}

void PagedColumn::copyOut(size_t first, size_t count, uint8_t * out) const
{
    Buffer::Epoch::Guard epoch;
    while (count > 0) {
        const size_t inPage = std::min(count, valuesPerPage() - (first & (valuesPerPage() - 1)));
        std::memcpy(out, at(first), inPage * _elementSize);
        out += inPage * _elementSize;
        first += inPage;
        count -= inPage;
        Buffer::Epoch::refreshOutermost();
    }
}

void PagedColumn::copyIn(size_t first, size_t count, const uint8_t * in)
{
    Buffer::Epoch::Guard epoch;
    while (count > 0) {
        const size_t inPage = std::min(count, valuesPerPage() - (first & (valuesPerPage() - 1)));
        std::memcpy(mutableAt(first), in, inPage * _elementSize);
        in += inPage * _elementSize;
        first += inPage;
        count -= inPage;
        Buffer::Epoch::refreshOutermost();
    }
}
