
#pragma once

#include "algebra/physical/Operator.hpp"
#include "algebra/physical/expressions.hpp"
#include "sql/SqlTuple.hpp"

class MemoryPool;
class StaticHashtable;

/// The tuples of a side of a join in a list in a memory pool (HashJoin.cpp): a node holds the next node, a
/// hash and the tuple
llvm::Value * genCreateListHeader(cg_voidptr_t memoryPool);
llvm::Type * getListNodeTy(llvm::Type * dataTy);
void genAppendEntryToList(cg_voidptr_t memoryPool, llvm::Value * headerPtr, llvm::Type * nodeTy, cg_hash_t hash, Sql::SqlTuple & tuple);
std::pair<cg_voidptr_t, cg_size_t> genListGetHeaderData(llvm::Value * headerPtr);

namespace Algebra {
namespace Physical {

/// The hash join operator
class HashJoin : public BinaryOperator {
public:
    using join_pair_vec_t = std::vector<std::pair<Expressions::exp_op_t, Expressions::exp_op_t>>;

    /// \param pairs: vector of (left expr, right expr) pairs; \p swapped: the left (build) side is the logical join's right side
    HashJoin(const logical_operator_t & logicalOperator,
            std::unique_ptr<Operator> left, std::unique_ptr<Operator> right,
            join_pair_vec_t pairs, QueryContext &queryContext, bool swapped = false);

    /// LEFT OUTER JOIN (Logical::Join::_nullExtended): the build side is the logical right side, a probe tuple without a match passes NULLs on
    void setOuter() { _outer = true; }

    virtual ~HashJoin();

    virtual void produce() override ;

    /// \returns The input whose tuples probe the table of the other one
    Operator * probeSide() const { return _rightChild.get(); }

    /// The tuples of the build side, in a list per worker of a parallel build, and the table over them; owned by the execution context
    struct State : public ExecutionResource {
        struct alignas(64) List {
            void * first = nullptr;
            void ** last = nullptr; // the next pointer of the last node, &first while empty
            size_t length = 0;
            MemoryPool * pool = nullptr;
        };
        std::vector<List> lists;
        StaticHashtable * table = nullptr;
        ~State() override;
        void release();
    };

private:
    void probeCandidate(cg_voidptr_t nodePtr);

    /// Passes the probe tuple on with NULL for the attributes of the build side
    void emitUnmatched();

    void consumeLeft(const iu_value_mapping_t & values) override;
    void consumeRight(const iu_value_mapping_t & values) override;

    join_pair_vec_t joinPairs;
    bool _swapped;
    bool _outer = false;
    bool _emptyBuild = false;      // no tuple of the build side was generated
    llvm::Value * _matched = nullptr; // of the current probe tuple

    State * _state = nullptr;
    bool _parallelBuild = false;   // the build side comes from the workers of a parallel scan
    llvm::Type * listNodeTy = nullptr;

    // stored tuple description
    std::vector<Sql::SqlType> storedTypes; // used to construct the SqlTuple
    std::unordered_map<iu_p_t, size_t> tupleMapping; // iu_p_t -> index into storedTypes

    const iu_value_mapping_t * rightIncoming;
};

} // end namespace Physical
} // end namespace Algebra
