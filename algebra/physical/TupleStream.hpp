//
// Created by Blum Thomas on 2020-06-16.
//

#ifndef PROTODB_TUPLESTREAM_HPP
#define PROTODB_TUPLESTREAM_HPP

#include "algebra/physical/Operator.hpp"

struct TableTarget;

namespace Algebra {
    namespace Physical {

/// The print operator
        class TupleStream : public UnaryOperator {
        public:
            TupleStream(const logical_operator_t & logicalOperator, std::unique_ptr<Operator> input, QueryContext &queryContext);

            virtual ~TupleStream();

            void produce() override;
            void consume(const iu_value_mapping_t & values, const Operator & src) override;

        private:
            void genCallbackCall(Native::Sql::SqlTuple* nativetuple);

            /// Writes the values into the row of the target in the types of its columns and appends the row
            void genAppend(TableTarget & target, const std::vector<Sql::Value *> & tupleValues);

            /// Fills a native tuple with the values and hands it to the sink
            void genEmit(const std::vector<Sql::Value *> & tupleValues);

            using column_t = std::tuple<iu_p_t>;
            std::vector<column_t> columns;

            uint64_t * tupleCount;
        };

    } // end namespace Physical
} // end namespace Algebra


#endif //PROTODB_TUPLESTREAM_HPP
