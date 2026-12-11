#include "foundations/TableTarget.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "codegen/CodeGen.hpp"
#include "foundations/Parallel.hpp"
#include "foundations/version_management.hpp"
#include "runtime/SqlValues.hpp"

bool TableTarget::supports(const std::vector<Sql::SqlType> & types)
{
    using ID = Sql::SqlType::TypeID;
    for (const Sql::SqlType & type : types) {
        const ID id = type.typeID;
        const bool fixed = id == ID::BoolID || id == ID::IntegerID || id == ID::LongIntegerID || id == ID::NumericID || id == ID::DateID || id == ID::TimestampID || id == ID::DoubleID || id == ID::LambdaID;
        if (!fixed || !type.nullable) return false;
    }
    return true;
}

TableTarget::TableTarget(std::vector<Table *> tables, std::vector<Sql::SqlType> types, branch_id_t branch, std::unordered_set<std::string> * seen) :
        tables(std::move(tables)), types(std::move(types)), branch(branch), seen(seen)
{
    auto & dataLayout = getThreadLocalCodeGen().getDefaultDataLayout();
    std::vector<size_t> sizes;
    for (const Sql::SqlType & type : this->types) {
        auto * structTy = llvm::cast<llvm::StructType>(Sql::toLLVMTy(type));
        rowSize = (rowSize + 7) & ~size_t(7);
        offsets.push_back(rowSize);
        nullOffsets.push_back(dataLayout.getStructLayout(structTy)->getElementOffset(1));
        sizes.push_back(dataLayout.getTypeAllocSize(structTy));
        rowSize += sizes.back();
    }
    rowSize = (rowSize + 7) & ~size_t(7);
    workers = std::max<size_t>(1, Parallel::threads);
    rowBuffers.assign(workers * rowSize, 0);
    collected.resize(workers);
    for (Table * table : this->tables) {
        if (table->getColumnCount() != this->types.size()) throw std::logic_error("a target table has other columns than the rows");
        for (size_t c = 0; c < this->types.size(); ++c) {
            if (table->getColumn(c).getElementSize() != sizes[c]) throw std::logic_error("a column of a target table has another size than in the rows");
        }
    }
}

void TableTarget::collect(size_t worker)
{
    const uint8_t * data = row(worker);
    collected[worker].insert(collected[worker].end(), data, data + rowSize);
}

void TableTarget::collect(const Native::Sql::SqlTuple & tuple)
{
    if (tuple.values.size() != types.size()) throw std::logic_error("a row of a target has other columns than its tables");
    for (size_t c = 0; c < types.size(); ++c) tuple.values[c]->store(row(0) + offsets[c]);
    collect(0);
}

uint64_t TableTarget::flush()
{
    uint64_t count = 0;
    auto append = [&](const std::vector<uint8_t> & data) {
        const size_t n = data.size() / rowSize;
        for (Table * table : tables) insert_raw_tuples(*table, branch, data.data(), n, rowSize, offsets, true);
        count += n;
    };
    std::vector<uint8_t> unique;
    std::string key;
    for (auto & data : collected) {
        for (size_t at = 0; at < data.size(); at += rowSize) {
            // a NULL stores the zeroed value, so that the bytes of two NULLs are equal
            for (size_t c = 0; c < types.size(); ++c) {
                uint8_t * column = data.data() + at + offsets[c];
                if (column[nullOffsets[c]] != 0) std::memset(column, 0, nullOffsets[c]);
            }
            if (seen == nullptr) continue;
            // equal numbers have equal bytes: 0 and -0, and the NaNs
            key.assign(reinterpret_cast<const char *>(data.data() + at), rowSize);
            for (size_t c = 0; c < types.size(); ++c) {
                if (types[c].typeID != Sql::SqlType::TypeID::DoubleID) continue;
                double value;
                std::memcpy(&value, key.data() + offsets[c], sizeof(value));
                if (value == 0.0) value = 0.0;
                else if (std::isnan(value)) value = std::numeric_limits<double>::quiet_NaN();
                std::memcpy(key.data() + offsets[c], &value, sizeof(value));
            }
            if (seen->insert(key).second) unique.insert(unique.end(), data.begin() + at, data.begin() + at + rowSize);
        }
        if (seen == nullptr) append(data);
        data.clear();
    }
    if (seen != nullptr) append(unique);
    rows += count;
    return count;
}

void TableTarget::collectRow(TableTarget * target, size_t worker)
{
    target->collect(worker);
}
