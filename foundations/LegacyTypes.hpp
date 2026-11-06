#pragma once

// The values of strings and the strings of values: integers, numerics, dates and timestamps

#include <cassert>
#include <cstdint>
#include <cstring>
#include <ostream>
#include <string>

#include "codegen/CodeGen.hpp"

/// The powers of ten, by which a numeric with so many digits behind the point is multiplied to be stored as an integer
static constexpr uint64_t numericShifts[19] = {
    1ull, 10ull, 100ull, 1000ull, 10000ull,
    100000ull, 1000000ull, 10000000ull, 100000000ull, 1000000000ull,
    10000000000ull, 100000000000ull, 1000000000000ull, 10000000000000ull, 100000000000000ull,
    1000000000000000ull, 10000000000000000ull, 100000000000000000ull, 1000000000000000000ull
};

// strings as values; errors are exceptions
int32_t castStringToIntegerValue(const char * str, size_t strLen);
uint64_t castStringToUnsignedLongIntegerValue(const char * str, size_t strLen);
int64_t castStringToNumericValue(const char * str, size_t strLen, unsigned len, unsigned precision);
/// The Julian day number of a date
uint32_t castStringToDateValue(const char * str, uint32_t strLen);
/// The milliseconds since the beginning of the Julian day 0
uint64_t castStringToTimestampValue(const char * str, uint32_t strLen);

// calls of them in generated code
cg_i32_t genCastStringToIntegerValueCall(cg_ptr8_t str, cg_size_t strLen);
cg_u64_t genCastStringToUnsignedLongIntegerValueCall(cg_ptr8_t str, cg_size_t strLen);
cg_i64_t genCastStringToNumericValueCall(cg_ptr8_t str, cg_size_t strLen, cg_unsigned_t len, cg_unsigned_t precision);
cg_u32_t genCastStringToDateValueCall(cg_ptr8_t str, cg_size_t strLen);
cg_u64_t genCastStringToTimestampValueCall(cg_ptr8_t str, cg_size_t strLen);

// values as strings
void printNumeric(unsigned len, unsigned precision, int64_t raw);
void printDate(int32_t raw);
void printTimestamp(uint64_t raw);
/// The ISO formats of PostgreSQL: YYYY-MM-DD, YYYY-MM-DD HH:MM:SS[.mmm]
std::string formatDate(uint32_t raw);
std::string formatTimestamp(uint64_t raw);
void printText(uintptr_t * ptr);
