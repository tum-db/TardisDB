// Lambda functions as values: the analysis of a lambda checks it against the signature of its type and generates its LLVM code, which the lambda stores; the statement that stores it compiles it (CompileAtInsert), a call links and compiles what is missing

#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "runtime/Array.hpp"
#include "sql/SqlType.hpp"
#include "sqlParser/Expression.hpp"

namespace Lambdas {

/// The types of a lambda, lambda(float8, (float8 -> float8) -> float8); a type holds the id of its signature
struct Signature {
    std::vector<Sql::SqlType> parameters;
    Sql::SqlType result;
    std::string text;
    bool higherOrder = false; // a parameter is a lambda
};

/// \returns The type as signatures spell it (float8, int4, ...)
std::string typeText(Sql::SqlType type);

/// \returns The type of lambda( ... ), in lower case; throws if it is none
Sql::SqlType parseType(const std::string & text);

/// \returns The type of the lambdas of these parameters and this result
Sql::SqlType lambdaType(const std::vector<Sql::SqlType> & parameters, Sql::SqlType result);

const Signature & signature(Sql::SqlType type);

/// A lambda, which lives as long as the process
struct Lambda {
    /// the compiled functions, first as the generated code loads them: of arguments that are not NULL, and of nullable ones
    std::atomic<void *> code[2] = {};

    uint32_t signature = 0;
    std::vector<std::string> parameters;
    sqlExpressions::Node body;
    std::string text; // lambda(x, y)(x + y)

    std::string function;                                // the name of its function
    std::string llvm;                                    // the LLVM code (bitcode) of the function: (arena, arguments, each with a NULL indicator) to (result, NULL indicator)
    std::vector<std::pair<std::string, void *>> symbols; // the functions of the runtime that the code calls by name
    Native::Sql::Arrays::QueryArenas resources;          // what the code refers to

    std::mutex latch; // of the members below, and while the LLVM code is generated
    std::map<std::vector<const Lambda *>, void *> applied[2]; // as code, the functions into which these arguments of lambda type are inlined
};

/// A function of a lambda: for any arguments, or with its arguments of lambda type inlined
struct Application {
    const Lambda * lambda;
    std::vector<const Lambda *> arguments; // inlined, or none
    bool nullable; // the arguments come with NULL indicators

    bool operator <(const Application & other) const { return std::tie(lambda, arguments, nullable) < std::tie(other.lambda, other.arguments, other.nullable); }
};

/// \returns The lambda of the text, checked against the signature, with its LLVM code
const Lambda * parse(const std::string & text, uint32_t signature);

const std::string & text(const Lambda * lambda);

/// \returns The lambda of the parameters without an argument, the others bound: constants, or lambdas
const Lambda * bind(const Lambda & lambda, const std::vector<std::optional<sqlExpressions::Node>> & arguments);

/// \returns The value as a constant of the type in a lambda
sqlExpressions::Node constant(const Native::Sql::Value & value, Sql::SqlType type);

/// \returns The function of the application: (arena, arguments, each with a NULL indicator if nullable) to (result, NULL indicator)
void * compile(const Application & application);

/// Compiles these applications at once, except those another thread compiles
void compile(const std::vector<Application> & applications);

/// A statement that stores lambdas (INSERT, UPDATE, COPY): the lambdas created while it runs are compiled at its end, all at once
class CompileAtInsert {
public:
    explicit CompileAtInsert(bool stores);
    ~CompileAtInsert();
    CompileAtInsert(const CompileAtInsert &) = delete;
    CompileAtInsert & operator=(const CompileAtInsert &) = delete;

    /// After the statement succeeded: compiles the lambdas, unless another such statement still runs, which then does
    void finish();

    /// \returns Whether the statement \p sql stores lambdas, by its first word
    static bool stores(const std::string & sql);

private:
    bool _active;
};

/// A call of lambdas in generated code: the functions it has called, by the lambda and its arguments of lambda type
struct CallSite {
    /// The address of a function, then the key it belongs to
    using entry_t = std::unique_ptr<uint64_t[]>;

    static constexpr uint64_t hashFactor = 0x9e3779b97f4a7c15ull;

    /// A hash table of entries with linear probing, at most half full; the generated code reads the slot of the hash only
    struct Table {
        uint64_t shift; // the slot of a hash is hash >> shift
        std::atomic<const uint64_t *> slots[1]; // in fact 2^(64 - shift); an entry without lambdas if empty

        size_t size() const { return size_t(1) << (64 - shift); }
        static Table * create(unsigned bits, const uint64_t * none);
    };

    CallSite(size_t keySize, bool nullable);
    ~CallSite();

    /// the calls of a key from which inlining its arguments of lambda type saves more time than it takes
    static constexpr size_t worthInlining = 16384;
    /// the keys whose arguments are inlined without knowing how often they are called
    static constexpr size_t inlinedAnyway = 64;

    const size_t keySize; // the lambda and its arguments of lambda type
    const bool nullable;
    bool inlineAll = false; // the announced keys: they are called often
    std::atomic<Table *> table;

    /// \returns The function of the key
    void * find(const Lambda * const * key)
    {
        const Table * t = table.load(std::memory_order_acquire);
        for (size_t i = hash(key) >> t->shift;; i = (i + 1) & (t->size() - 1)) {
            const uint64_t * entry = t->slots[i].load(std::memory_order_acquire);
            if (std::memcmp(entry + 1, key, 8 * keySize) == 0) return reinterpret_cast<void *>(entry[0]);
            if (entry == _none.get()) return resolve(key);
        }
    }

    /// Compiles the function of the key, and lambdas announced meanwhile
    void * resolve(const Lambda * const * key);

    /// A key that will probably be called: the workers share the compilation of those announced
    void announce(const Lambda * const * key);

private:
    using key_t = std::vector<const Lambda *>;

    uint64_t hash(const Lambda * const * key) const
    {
        uint64_t h = 0; // as the generated code
        for (size_t i = 0; i < keySize; ++i) h = (h ^ reinterpret_cast<uint64_t>(key[i])) * hashFactor;
        return h;
    }

    Application target(const key_t & key, bool announced);
    void insert(Table & table, const uint64_t * entry);
    void compileAnnounced();

    std::mutex _latch;
    std::map<key_t, entry_t> _entries;
    std::atomic<size_t> _inlined{0}; // the keys whose arguments were inlined for this call
    std::set<key_t> _known;
    std::vector<key_t> _announced; // of the known, those not compiled yet
    std::atomic<bool> _pending{false};
    entry_t _none;
    std::vector<Table *> _tables; // the current one last; workers may read the earlier ones
};

/// A call with arguments left open in generated code; its values by address, as Native::Sql::Value::load() reads them
struct PartialSite {
    std::vector<Sql::SqlType> types; // of the arguments, unknown for those left open

    /// \returns The lambda of the open arguments; \p lambda and the arguments of lambda type are not NULL
    const Lambda * bind(const Lambda * lambda, void * const * values, const bool * nulls);

private:
    std::mutex _latch;
    std::map<std::pair<const Lambda *, std::vector<std::string>>, const Lambda *> _bound;
};

} // end namespace Lambdas
