//
// Created by josef on 31.12.16.
//

#include "algebra/physical/TableScan.hpp"

#include "codegen/LLVMCompat.hpp"
#include "foundations/version_management.hpp"
#include <atomic>
#include <unordered_map>

#include "sql/SqlTuple.hpp"
#include "algebra/physical/Print.hpp"
#include "algebra/physical/Select.hpp"
#include "algebra/physical/Map.hpp"
#include "algebra/physical/Aggregation.hpp"
#include "algebra/physical/Window.hpp"
#include "algebra/physical/TupleStream.hpp"
#include "algebra/physical/Pipeline.hpp"
#include "foundations/Parallel.hpp"

using namespace Sql;

namespace Algebra {
namespace Physical {

static void scan_run(void * state, void * function, void * context)
{
    auto * s = static_cast<TableScan::ParallelState *>(state);
#if !INTERVAL_VISIBILITY
    // the lineage maps are built after the query has been compiled
    auto & executionContext = static_cast<QueryContext *>(context)->executionContext;
    auto it = executionContext.branch_lineages.find(s->branch);
    s->lineage = (it != executionContext.branch_lineages.end()) ? &it->second : nullptr;
#endif
    Parallel::runMorsels(Parallel::threads, s->tuples, 1, reinterpret_cast<Parallel::morsel_function_t>(function), s->morselSize);
}

// copies the candidates, since updates of the scanned tuples may add to the index
static size_t index_probe(void * state)
{
    auto * s = static_cast<TableScan::ProbeState *>(state);
    s->index->lookup(s->key, s->candidates);
    return s->candidates.size();
}

static void * index_candidates(void * state)
{
    return static_cast<TableScan::ProbeState *>(state)->candidates.data();
}

// get_latest_entry writes the reader into the shared context, which workers must not do
static const void * scan_latest_entry(size_t tid, void * state)
{
    auto * s = static_cast<TableScan::ParallelState *>(state);
    return get_latest_entry_of_reader(tid, *s->table, s->branch, s->label, s->lineage, s->limits.empty() ? nullptr : s->limits.data());
}

TableScan::TableScan(const logical_operator_t & logicalOperator, Table & table, branch_id_t branchId, QueryContext &queryContext) :
        NullaryOperator(std::move(logicalOperator), queryContext),
        table(table),
        branchId(branchId)
{
    // collect all information which is necessary to access the columns
    for (auto iu : getRequired()) {
        auto ci = getColumnInformation(iu);
        if (ci->columnName.compare("tid") == 0) {
            continue;
        }

        // a nullable column holds the null indicator beside each value
        SqlType storedSqlType = ci->type;

        size_t tableSize = table.size();
        llvm::Type * elemTy = toLLVMTy(storedSqlType);
        llvm::Type * columnTy = llvm::ArrayType::get(elemTy, tableSize);
        llvm::Value * columnPtr = nullptr; // the values in place: genInPlaceElemPtr()
        size_t columnIndex = ci->index;

        columns.emplace_back(ci, columnTy, columnPtr, columnIndex, nullptr);
    }
}

TableScan::~TableScan()
{ }

bool TableScan::convertsIn(ci_p_t ci) const
{
    // a branch without the column in its schema keeps the stored values, also in its writes
    const auto & schema = table.getSchema(branchId);
    return std::find(schema.begin(), schema.end(), ci->index) != schema.end();
}

void TableScan::produce()
{
    auto & funcGen = _codeGen.getCurrentFunctionGen();

    if (!prepare()) return;  // nothing to produce
    const size_t tableSize = table.size();
    auto & logicalScan = static_cast<const Logical::TableScan &>(_logicalOperator);
    if (logicalScan.getIndex() != nullptr) {
        produceIndexProbe(*logicalScan.getIndex(), logicalScan.getIndexKey());
        return;
    }
    if (runsParallel()) {
        produceParallel();
        return;
    }

    // iterate over all tuples
    genScanLoopBegin();
#ifdef __APPLE__
    LoopGen scanLoop(funcGen, {{"index", cg_size_t(0ull)}});
#else
    LoopGen scanLoop(funcGen, {{"index", cg_size_t(0ul)}});
#endif
    cg_size_t tid(scanLoop.getLoopVar(0));
    {
        LoopBodyGen bodyGen(scanLoop);
        genScanLoopRefresh(tid.getValue());

        IfGen visibilityCheck(isVisible(tid, branchId));
        {
            produce(tid, branchId);
        }
        visibilityCheck.EndIf();
    }
    cg_size_t nextIndex = tid + 1ul;
    scanLoop.loopDone(nextIndex < tableSize, {nextIndex});
    genScanLoopEnd();
}


void TableScan::produce(cg_tid_t tid, branch_id_t branchId) {
    iu_value_mapping_t values;

    iu_set_t required = getRequired();

    cg_voidptr_t resultPtr;
    cg_bool_t ptrIsNotNull(false);
    std::unique_ptr<IfGen> seesVersion;
    if (branchId != master_branch_id) {
        resultPtr = genGetLatestEntryCall(tid,branchId);
        ptrIsNotNull = nullPointerCheck(resultPtr);
#if LAZY_MEMBERSHIP
        // the branch contains tuples of its parent whose versions it does not see
        seesVersion = std::make_unique<IfGen>(_codeGen->CreateICmpNE(resultPtr.getValue(),
                _codeGen->CreateIntToPtr(cg_size_t(1ul).getValue(), resultPtr.getValue()->getType())));
#endif
    }


    size_t i = 0;
    for (auto iu : required) {
        // the final value
        value_op_t sqlValue;

        if (iu->columnInformation->columnName.compare("tid") == 0) {

            //Add tid to the produced values
            llvm::Value *tidValue = tid.getValue();
            tidSqlValue = std::make_unique<LongInteger>(tidValue);
            values[iu] = tidSqlValue.get();
        } else {
            column_t & column = columns[i];

            ci_p_t ci = std::get<0>(column);

            llvm::Value *elemPtr;
            if (branchId != master_branch_id) {
                elemPtr = getBranchElemPtr(tid,column,resultPtr,ptrIsNotNull);
            } else {
                elemPtr = getMasterElemPtr(tid,column);
            }

            // load the SQL value, of a nullable column with its null indicator; a converted column may convert others
            if (ci->converted() && convertsIn(ci)) {
                std::get<4>(column) = _conversions.load(ci, [&](size_t index) -> llvm::Value * {
                    if (index == ci->index) return elemPtr;
                    ci_p_t other = table.getCI(index);
                    llvm::Type * otherTy = llvm::ArrayType::get(toLLVMTy(other->type), table.size());
                    column_t read(other, otherTy, nullptr, index, nullptr);
                    return branchId != master_branch_id ? getBranchElemPtr(tid, read, resultPtr, ptrIsNotNull) : getMasterElemPtr(tid, read);
                });
            } else {
                std::get<4>(column) = Value::load(elemPtr, ci->type);
            }

            // map the value to the according iu
            values[iu] = std::get<4>(column).get();

            i += 1;
        }
    }

    emit(values);
    if (seesVersion) {
        seesVersion->EndIf();
    }
}

llvm::Value *TableScan::getMasterElemPtr(cg_tid_t &tid, column_t &column) {
    return genInPlaceElemPtr(std::get<0>(column), tid.getValue());
}

llvm::Value *TableScan::getBranchElemPtr(cg_tid_t &tid, column_t &column, cg_voidptr_t &resultPtr, cg_bool_t &ptrIsNotNull) {
    IfGen check( _codeGen.getCurrentFunctionGen(), ptrIsNotNull, {{"elemPtr", cg_int_t(0)}} );
    {
        llvm::Value * valuePtr = tupleToElemPtr(resultPtr,column);
        check.setVar(0, valuePtr);
    }
    check.Else();
    {
        llvm::Value *elemPtr = getMasterElemPtr(tid,column);
        check.setVar(0, elemPtr);
    }
    check.EndIf();
    return check.getResult(0);
}

bool TableScan::prepare()
{
    if (table.size() < 1) return false;
    prepare_scan(table, branchId);
    return true;
}

void TableScan::produceCandidates(llvm::Value * count, llvm::Value * tids)
{
    auto & funcGen = _codeGen.getCurrentFunctionGen();
    llvm::Type * i64Ty = llvm::Type::getInt64Ty(_codeGen.getLLVMContext());
    genScanLoopBegin();
    LoopGen loop(funcGen, _codeGen->CreateICmpULT(cg_size_t(0ul).getValue(), count), {{"candidate", cg_size_t(0ul)}});
    cg_size_t candidate(loop.getLoopVar(0));
    {
        LoopBodyGen bodyGen(loop);
        genScanLoopRefresh(candidate.getValue());
        cg_tid_t tid(_codeGen->CreateLoad(i64Ty, _codeGen->CreateGEP(i64Ty, tids, candidate.getValue())));
        IfGen visibilityCheck(isVisible(tid, branchId));
        {
            produce(tid, branchId);
        }
        visibilityCheck.EndIf();
    }
    cg_size_t next = candidate + 1ul;
    loop.loopDone(_codeGen->CreateICmpULT(next.getValue(), count), {next});
    genScanLoopEnd();
}

void TableScan::produceIndexProbe(const BranchIndex & index, const std::string & key)
{
    auto & context = _codeGen.getLLVMContext();
    llvm::Type * i64Ty = llvm::Type::getInt64Ty(context);

    auto owned = std::make_unique<ProbeState>();
    ProbeState & state = *owned;
    _context.executionContext.acquireResource(std::move(owned));
    state.index = &index;
    state.key = key;

    auto & moduleGen = _codeGen.getCurrentModuleGen();
    llvm::Function * probe = LLVMCompat::getOrInsertFunction(moduleGen.getModule(), "index_probe",
            llvm::TypeBuilder<size_t (void *), false>::get(context));
    moduleGen.addFunctionMapping(probe, (void *) &index_probe);
    llvm::Function * candidatesFunc = LLVMCompat::getOrInsertFunction(moduleGen.getModule(), "index_candidates",
            llvm::TypeBuilder<void * (void *), false>::get(context));
    moduleGen.addFunctionMapping(candidatesFunc, (void *) &index_candidates);

    llvm::Value * statePtr = cg_ptr8_t::fromRawPointer(&state).getValue();
    llvm::Value * count = _codeGen->CreateCall(probe, {statePtr});
    llvm::Value * candidates = _codeGen->CreatePointerCast(_codeGen->CreateCall(candidatesFunc, {statePtr}), llvm::PointerType::getUnqual(i64Ty));
    produceCandidates(count, candidates);
}

bool TableScan::isParallelPipeline()
{
    return reachesParallelSink(*this);
}

size_t TableScan::morselSize() const
{
    // a tuple of a cross product is as much work as many
    return probesCrossProduct(*this) ? std::max<size_t>(1, Parallel::morselSize / 64) : Parallel::morselSize;
}

bool TableScan::runsParallel()
{
    auto & logicalScan = static_cast<const Logical::TableScan &>(_logicalOperator);
    // a table of one morsel stays with the serial code, which saves the workers and the code of their groups
    return table.size() > morselSize() && logicalScan.getIndex() == nullptr && Parallel::threads > 1 && isParallelPipeline();
}

void TableScan::produceParallel()
{
    auto & context = _codeGen.getLLVMContext();
    auto owned = std::make_unique<ParallelState>();
    _parallel = owned.get();
    _parallel->table = &table;
    _parallel->branch = branchId;
    _parallel->tuples = table.size();
    _parallel->morselSize = morselSize();
#if INTERVAL_VISIBILITY
    Database & db = table.getDatabase();
    _parallel->label = db._identL[db.getIdent(branchId)];
#elif COMPILED_LINEAGE
    // the branch tree does not change while the query runs
    _parallel->limits = table.getDatabase().lineageLimits(branchId);
#endif
    _context.executionContext.acquireResource(std::move(owned));

    // the scan loop over a morsel and the operators above it form their own function
    llvm::Function * morsel;
    {
        // a name of its own: the scans of a query (e.g. both sides of a join) may share a logical id
        static std::atomic<uint64_t> morsels{0};
        FunctionGen funcGen(_codeGen.getCurrentModuleGen(), "table_scan_morsel_" + std::to_string(++morsels),
                            llvm::TypeBuilder<void (size_t, size_t, size_t, size_t), false>::get(context));
        _context.parallelPipeline = true;
        llvm::Value * begin = funcGen.getArg(0);
        llvm::Value * end = funcGen.getArg(1);
        genScanLoopBegin();
        LoopGen scanLoop(funcGen, _codeGen->CreateICmpULT(begin, end), {{"index", begin}});
        cg_size_t tid(scanLoop.getLoopVar(0));
        {
            LoopBodyGen bodyGen(scanLoop);
            genScanLoopRefresh(tid.getValue());
            IfGen visibilityCheck(isVisible(tid, branchId));
            {
                produce(tid, branchId);
            }
            visibilityCheck.EndIf();
        }
        cg_size_t nextIndex = tid + 1ul;
        scanLoop.loopDone(_codeGen->CreateICmpULT(nextIndex.getValue(), end), {nextIndex});
        for (auto & finish : _context.morselEnd) finish();
        _context.morselEnd.clear();
        genScanLoopEnd();
        _context.parallelPipeline = false;
        morsel = funcGen.getFunction();
    }

    llvm::FunctionType * runTy = llvm::TypeBuilder<void (void *, void *, void *), false>::get(context);
    llvm::Function * run = LLVMCompat::getOrInsertFunction(getThreadLocalCodeGen().getCurrentModuleGen().getModule(), "table_scan_run", runTy);
    getThreadLocalCodeGen().getCurrentModuleGen().addFunctionMapping(run, (void *) &scan_run);
    _codeGen->CreateCall(run, {cg_ptr8_t::fromRawPointer(_parallel).getValue(),
            _codeGen->CreatePointerCast(morsel, LLVMCompat::getInt8PtrTy(context)), _codeGen.getCurrentFunctionGen().getArg(1)});
}

llvm::Value * TableScan::genChainWalkCall(cg_tid_t tid, branch_id_t branchId) {
    if (_parallel != nullptr) {
        llvm::FunctionType * funcTy = llvm::TypeBuilder<void * (size_t, void *), false>::get(_codeGen.getLLVMContext());
        llvm::Function * func = LLVMCompat::getOrInsertFunction(getThreadLocalCodeGen().getCurrentModuleGen().getModule(), "table_scan_latest_entry", funcTy);
        getThreadLocalCodeGen().getCurrentModuleGen().addFunctionMapping(func, (void *) &scan_latest_entry);
        return _codeGen->CreateCall(func, {tid.getValue(), cg_ptr8_t::fromRawPointer(_parallel).getValue()});
    }
    llvm::FunctionType * funcTy = llvm::TypeBuilder<void * (size_t, void *, branch_id_t, void *), false>::get(_codeGen.getLLVMContext());
    llvm::Function * func = LLVMCompat::getOrInsertFunction(getThreadLocalCodeGen().getCurrentModuleGen().getModule(), "get_latest_entry", funcTy);
    getThreadLocalCodeGen().getCurrentModuleGen().addFunctionMapping(func,(void *)&get_latest_entry);
    return _codeGen->CreateCall(func, {tid, cg_ptr8_t::fromRawPointer(&table), cg_u32_t(branchId), _codeGen.getCurrentFunctionGen().getArg(1)});
}

cg_voidptr_t TableScan::genGetLatestEntryCall(cg_tid_t tid, branch_id_t branchId) {
    std::unique_lock<std::mutex> scanLatch(table._scanLatch);
    auto versionMap = table._versionMaps.find(branchId);
    const bool hasVersionMap = (versionMap != table._versionMaps.end());
    scanLatch.unlock();
    if (hasVersionMap) {
        // the version map names the version of every tuple; it does not move while the query runs
        llvm::Type * i64Ty = llvm::Type::getInt64Ty(_codeGen.getLLVMContext());
        llvm::Value * versions = _codeGen->CreateIntToPtr(cg_size_t(reinterpret_cast<uintptr_t>(versionMap->second.data())).getValue(), llvm::PointerType::getUnqual(i64Ty));
        // main may redirect an entry from its in-place version to a copy meanwhile (InPlaceWrites)
        llvm::Value * version = LLVMCompat::makeMonotonic(_codeGen->CreateLoad(i64Ty, _codeGen->CreateGEP(i64Ty, versions, tid.getValue())), sizeof(uintptr_t));
        return cg_voidptr_t( _codeGen->CreateIntToPtr(version, LLVMCompat::getInt8PtrTy(_codeGen.getLLVMContext())) );
    }
#if INTERVAL_VISIBILITY
    if (!table.headsKnown()) {
        // rows were loaded without maintaining the head identifiers: always walk the chain
        return cg_voidptr_t( genChainWalkCall(tid, branchId) );
    }
    // Fast path compiled into the scan loop: if no version of another branch precedes the
    // in-place version and the reader's label lies in the label of its identifier, the tuple
    // is read in place (nullptr); otherwise the chain is walked in get_latest_entry.
    auto & context = _codeGen.getLLVMContext();
    llvm::Type * i8PtrTy = LLVMCompat::getInt8PtrTy(context);
    llvm::Type * i32Ty = llvm::Type::getInt32Ty(context);
    llvm::Type * i64Ty = llvm::Type::getInt64Ty(context);
    Database & db = table.getDatabase();

    // the labels and the head identifiers do not move while the query runs
    const uint64_t readerLabel = db._identL[db.getIdent(branchId)];

    llvm::Value * heads = _codeGen->CreateIntToPtr(cg_size_t(reinterpret_cast<uintptr_t>(table._head_ident.data())).getValue(), llvm::PointerType::getUnqual(i32Ty));
    // writers of other branches may store invalid_ident meanwhile (prepend_version)
    llvm::Value * head = LLVMCompat::makeMonotonic(_codeGen->CreateLoad(i32Ty, _codeGen->CreateGEP(i32Ty, heads, tid.getValue())), sizeof(ident_t));
    llvm::Value * headIsInPlace = _codeGen->CreateICmpNE(head, llvm::ConstantInt::get(i32Ty, invalid_ident));
    llvm::Value * ident = _codeGen->CreateZExt(_codeGen->CreateSelect(headIsInPlace, head, llvm::ConstantInt::get(i32Ty, 0)), i64Ty);
    llvm::Value * labelsL = _codeGen->CreateIntToPtr(cg_size_t(reinterpret_cast<uintptr_t>(db._identL.data())).getValue(), llvm::PointerType::getUnqual(i64Ty));
    llvm::Value * labelsR = _codeGen->CreateIntToPtr(cg_size_t(reinterpret_cast<uintptr_t>(db._identR.data())).getValue(), llvm::PointerType::getUnqual(i64Ty));
    llvm::Value * l = _codeGen->CreateLoad(i64Ty, _codeGen->CreateGEP(i64Ty, labelsL, ident));
    llvm::Value * r = _codeGen->CreateLoad(i64Ty, _codeGen->CreateGEP(i64Ty, labelsR, ident));
    llvm::Value * reader = cg_size_t(readerLabel).getValue();
    llvm::Value * inPlace = _codeGen->CreateAnd(headIsInPlace,
                            _codeGen->CreateAnd(_codeGen->CreateICmpULE(l, reader), _codeGen->CreateICmpULE(reader, r)));

    IfGen slowPath(_codeGen.getCurrentFunctionGen(), _codeGen->CreateNot(inPlace), {{"latest", cg_size_t(0ul)}});
    {
        llvm::Value * result = genChainWalkCall(tid, branchId);
        slowPath.setVar(0, _codeGen->CreatePtrToInt(result, i64Ty));
    }
    slowPath.EndIf();
    return cg_voidptr_t( _codeGen->CreateIntToPtr(slowPath.getResult(0), i8PtrTy) );
#elif COMPILED_LINEAGE
    if (!table.headsKnown()) {
        return cg_voidptr_t( genChainWalkCall(tid, branchId) );
    }
    // as with the labels: if the in-place version heads the chain and the reader sees it, the tuple
    // is read in place (nullptr); the test is one lookup in the reader's limits, whose array is fixed
    // when the query is compiled
    auto & context = _codeGen.getLLVMContext();
    llvm::Type * i8PtrTy = LLVMCompat::getInt8PtrTy(context);
    llvm::Type * i32Ty = llvm::Type::getInt32Ty(context);
    llvm::Type * i64Ty = llvm::Type::getInt64Ty(context);
    const uint32_t * limits;
    if (_parallel != nullptr) {
        limits = _parallel->limits.data();
    } else {
        auto owned = std::make_unique<LimitsState>();
        owned->limits = table.getDatabase().lineageLimits(branchId);
        limits = owned->limits.data();
        _context.executionContext.acquireResource(std::move(owned));
    }

    llvm::Value * stamps = _codeGen->CreateIntToPtr(cg_size_t(reinterpret_cast<uintptr_t>(table._head_stamp.data())).getValue(), llvm::PointerType::getUnqual(i64Ty));
    // writers of other branches may store invalid_stamp meanwhile (prepend_version)
    llvm::Value * stamp = LLVMCompat::makeMonotonic(_codeGen->CreateLoad(i64Ty, _codeGen->CreateGEP(i64Ty, stamps, tid.getValue())), sizeof(uint64_t));
    llvm::Value * headIsInPlace = _codeGen->CreateICmpNE(stamp, llvm::ConstantInt::get(i64Ty, invalid_stamp));
    llvm::Value * writer = _codeGen->CreateSelect(headIsInPlace, _codeGen->CreateLShr(stamp, 32), llvm::ConstantInt::get(i64Ty, 0));
    llvm::Value * creationTs = _codeGen->CreateTrunc(stamp, i32Ty);
    llvm::Value * limitsPtr = _codeGen->CreateIntToPtr(cg_size_t(reinterpret_cast<uintptr_t>(limits)).getValue(), llvm::PointerType::getUnqual(i32Ty));
    llvm::Value * limit = _codeGen->CreateLoad(i32Ty, _codeGen->CreateGEP(i32Ty, limitsPtr, writer));
    llvm::Value * inPlace = _codeGen->CreateAnd(headIsInPlace, _codeGen->CreateICmpULT(creationTs, limit));

    IfGen slowPath(_codeGen.getCurrentFunctionGen(), _codeGen->CreateNot(inPlace), {{"latest", cg_size_t(0ul)}});
    {
        llvm::Value * result = genChainWalkCall(tid, branchId);
        slowPath.setVar(0, _codeGen->CreatePtrToInt(result, i64Ty));
    }
    slowPath.EndIf();
    return cg_voidptr_t( _codeGen->CreateIntToPtr(slowPath.getResult(0), i8PtrTy) );
#else
    return cg_voidptr_t( genChainWalkCall(tid, branchId) );
#endif
}

cg_bool_t TableScan::nullPointerCheck(cg_voidptr_t &ptr) {
#ifdef __APPLE__
    return cg_bool_t(cg_size_t(_codeGen->CreatePtrToInt(ptr, _codeGen->getIntNTy(64))) != cg_size_t(0ull));
#else
    return cg_bool_t(cg_size_t(_codeGen->CreatePtrToInt(ptr, _codeGen->getIntNTy(64))) != cg_size_t(0ul));
#endif
}

llvm::Value *TableScan::tupleToElemPtr(cg_voidptr_t &ptr, column_t &column) {
    // a version written before a column was added reads its default
    return genVersionAttributePtr(table, ptr.getValue(), std::get<3>(column));
}

cg_bool_t TableScan::isVisible(cg_tid_t tid, cg_branch_id_t branchId)
{
    // the parameter is the scanned branch, which is known when the scan is compiled
    return genMembershipTest(table.getMembership(), tid, branchId.getValue(), this->branchId);
}

} // end namespace Physical
} // end namespace Algebra
