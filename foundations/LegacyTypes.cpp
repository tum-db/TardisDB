// The values of strings and the strings of values: integers, numerics, dates and timestamps

#include "foundations/LegacyTypes.hpp"

#include <cstdint>
#include <cstdio>
#include <string>

#include "codegen/LLVMCompat.hpp"

namespace {

/// The characters of a value without the blanks around it, read from the front
struct Input {
    const char * at;
    const char * end;

    Input(const char * str, size_t length) : at(str), end(str + length) {
        for (; at < end && *at == ' '; ++at) { }
        for (; at < end && end[-1] == ' '; --end) { }
    }

    bool done() const { return at == end; }
    bool digit() const { return at < end && *at >= '0' && *at <= '9'; }

    /// Skips the character if it is the next one
    bool skip(char c) {
        if (at == end || *at != c) return false;
        ++at;
        return true;
    }

    /// Skips a sign; whether it is a minus
    bool negative() { return skip('-') || (skip('+') && false); }

    /// Reads a number of 1 to \p most digits; false without one
    bool number(unsigned & value, unsigned most) {
        value = 0;
        unsigned count = 0;
        for (; digit() && count < most; ++at, ++count) value = value * 10 + static_cast<unsigned>(*at - '0');
        return count > 0;
    }
};

struct Date { int64_t year; unsigned month, day; };

struct Time { unsigned hour, minute, second, ms; };

constexpr uint64_t msPerSecond = 1000, msPerMinute = 60 * msPerSecond, msPerHour = 60 * msPerMinute, msPerDay = 24 * msPerHour;

// Dates are stored as Julian day numbers. The calculation starts its years in March, so that a leap day is the last of
// its year, and 5200 years (13 cycles of 400 years) before the year 0, so that no count is negative.
constexpr int64_t cycles = 13, daysPerCycle = 146097;
constexpr int64_t firstDay = 1721120 - cycles * daysPerCycle; // 1721120 is the day 0000-03-01
constexpr int64_t daysBeforeMonth[12] = {0, 31, 61, 92, 122, 153, 184, 214, 245, 275, 306, 337}; // from March on

int64_t daysBeforeYear(int64_t year) { return year * 365 + year / 4 - year / 100 + year / 400; }

uint32_t toDayNumber(const Date & date) {
    const int64_t year = date.year + cycles * 400 - (date.month < 3 ? 1 : 0);
    return static_cast<uint32_t>(firstDay + daysBeforeYear(year) + daysBeforeMonth[(date.month + 9) % 12] + date.day - 1);
}

Date fromDayNumber(int64_t number) {
    int64_t days = number - firstDay;
    int64_t year = days * 400 / daysPerCycle; // at most one off
    while (daysBeforeYear(year + 1) <= days) ++year;
    while (daysBeforeYear(year) > days) --year;
    days -= daysBeforeYear(year);
    unsigned month = 11;
    while (daysBeforeMonth[month] > days) --month;
    const bool nextYear = month >= 10; // January and February
    return {year - cycles * 400 + (nextYear ? 1 : 0), nextYear ? month - 9 : month + 3, static_cast<unsigned>(days - daysBeforeMonth[month]) + 1};
}

Time timeOf(uint64_t raw) {
    const uint64_t ms = raw % msPerDay;
    return {static_cast<unsigned>(ms / msPerHour), static_cast<unsigned>(ms % msPerHour / msPerMinute),
            static_cast<unsigned>(ms % msPerMinute / msPerSecond), static_cast<unsigned>(ms % msPerSecond)};
}

/// Reads YYYY-MM-DD
bool readDate(Input & in, Date & date) {
    unsigned year;
    if (!in.number(year, 4) || !in.skip('-') || !in.number(date.month, 2) || !in.skip('-') || !in.number(date.day, 2)) return false;
    date.year = year;
    return date.month >= 1 && date.month <= 12 && date.day >= 1 && date.day <= 31;
}

/// Reads HH:MM:SS[.fraction]; digits of the fraction beyond milliseconds are cut off
bool readTime(Input & in, Time & time) {
    if (!in.number(time.hour, 2) || !in.skip(':') || !in.number(time.minute, 2) || !in.skip(':') || !in.number(time.second, 2)) return false;
    time.ms = 0;
    if (in.skip('.')) {
        for (unsigned unit = 100; in.digit(); ++in.at, unit /= 10) time.ms += unit * static_cast<unsigned>(*in.at - '0');
    }
    return time.hour < 24 && time.minute < 60 && time.second < 60;
}

[[noreturn]] void invalid(const char * message, const char *, size_t) { throw message; }

} // end anonymous namespace

/// The digits up to a point or the end, at most 10
static uint64_t readInteger(const char * str, size_t length, bool & negative)
{
    Input in(str, length);
    negative = in.negative();
    if (in.done()) invalid("invalid input syntax for type integer", str, length);
    uint64_t value = 0;
    unsigned digits = 0;
    for (; in.digit(); ++in.at, ++digits) value = value * 10 + static_cast<uint64_t>(*in.at - '0');
    if (!in.done() && *in.at != '.') invalid("invalid input syntax for type integer", str, length);
    if (digits > 10) invalid("integer out of range", str, length);
    return value;
}

uint64_t castStringToUnsignedLongIntegerValue(const char * str, size_t strLen)
{
    bool negative;
    return readInteger(str, strLen, negative);
}

int32_t castStringToIntegerValue(const char * str, size_t strLen)
{
    bool negative;
    const int64_t value = static_cast<int64_t>(readInteger(str, strLen, negative));
    return static_cast<int32_t>(negative ? -value : value);
}

cg_u64_t genCastStringToUnsignedLongIntegerValueCall(cg_ptr8_t str, cg_size_t strLen)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();

    llvm::FunctionType * funcTy = llvm::TypeBuilder<uint64_t (const char *, size_t), false>::get(context);
    llvm::CallInst * result = codeGen.CreateCall(&castStringToIntegerValue, funcTy, {str, strLen});

    return cg_u64_t( llvm::cast<llvm::Value>(result) );
}

cg_i32_t genCastStringToIntegerValueCall(cg_ptr8_t str, cg_size_t strLen)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();

    llvm::FunctionType * funcTy = llvm::TypeBuilder<int32_t (const char *, size_t), false>::get(context);
    llvm::CallInst * result = codeGen.CreateCall(&castStringToIntegerValue, funcTy, {str, strLen});

    return cg_i32_t( llvm::cast<llvm::Value>(result) );
}

int64_t castStringToNumericValue(const char * str, size_t strLen, unsigned, unsigned precision)
{
    Input in(str, strLen);
    const bool negative = in.negative();
    if (in.done()) invalid("invalid input syntax for type numeric", str, strLen);
    int64_t value = 0;
    unsigned whole = 0, scale = 0;
    for (; in.digit(); ++in.at, ++whole) value = value * 10 + (*in.at - '0');
    if (in.skip('.')) {
        for (; !in.done() && in.end[-1] == '0'; --in.end) { } // zeros at the end add no digits
        for (; in.digit(); ++in.at, ++scale) value = value * 10 + (*in.at - '0');
    }
    if (!in.done()) invalid("invalid input syntax for type numeric", str, strLen);
    if (whole > 18 || scale > precision) invalid("numeric value with more digits than its type", str, strLen);
    value *= static_cast<int64_t>(numericShifts[precision - scale]);
    return negative ? -value : value;
}

cg_i64_t genCastStringToNumericValueCall(cg_ptr8_t str, cg_size_t strLen, cg_unsigned_t len, cg_unsigned_t precision)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();

    llvm::FunctionType * funcTy = llvm::TypeBuilder<int64_t (const char *, size_t, unsigned, unsigned), false>::get(context);
    llvm::CallInst * result = codeGen.CreateCall(&castStringToNumericValue, funcTy, {str, strLen, len, precision});

    return cg_i64_t( llvm::cast<llvm::Value>(result) );
}

void printNumeric(unsigned, unsigned precision, int64_t raw)
{
    const uint64_t magnitude = raw < 0 ? 0 - static_cast<uint64_t>(raw) : static_cast<uint64_t>(raw);
    const uint64_t unit = numericShifts[precision];
    printf("%s%llu", raw < 0 ? "-" : "", static_cast<unsigned long long>(magnitude / unit));
    if (precision > 0) printf(".%0*llu", static_cast<int>(precision), static_cast<unsigned long long>(magnitude % unit));
}

uint32_t castStringToDateValue(const char * str, uint32_t strLen)
{
    Input in(str, strLen);
    Date date;
    if (!readDate(in, date) || !in.done()) invalid("invalid input syntax for type date", str, strLen);
    return toDayNumber(date);
}

cg_u32_t genCastStringToDateValueCall(cg_ptr8_t str, cg_size_t strLen)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();

    llvm::FunctionType * funcTy = llvm::TypeBuilder<uint32_t (const char *, size_t), false>::get(context);
    llvm::CallInst * result = codeGen.CreateCall(&castStringToDateValue, funcTy, {str, strLen});

    return cg_u32_t( llvm::cast<llvm::Value>(result) );
}

uint64_t castStringToTimestampValue(const char * str, uint32_t strLen)
{
    Input in(str, strLen);
    Date date;
    Time time = {0, 0, 0, 0}; // a date alone is its midnight
    bool valid = readDate(in, date);
    if (valid && !in.done()) valid = (in.skip(' ') || in.skip('T')) && readTime(in, time) && in.done();
    if (!valid) invalid("invalid input syntax for type timestamp", str, strLen);
    return toDayNumber(date) * msPerDay + time.hour * msPerHour + time.minute * msPerMinute + time.second * msPerSecond + time.ms;
}

cg_u64_t genCastStringToTimestampValueCall(cg_ptr8_t str, cg_size_t strLen)
{
    auto & codeGen = getThreadLocalCodeGen();
    auto & context = codeGen.getLLVMContext();

    llvm::FunctionType * funcTy = llvm::TypeBuilder<uint64_t (const char *, size_t), false>::get(context);
    llvm::CallInst * result = codeGen.CreateCall(&castStringToTimestampValue, funcTy, {str, strLen});

    return cg_u64_t( llvm::cast<llvm::Value>(result) );
}

/// Writes YYYY-MM-DD
static size_t writeDate(char * buffer, size_t size, int64_t raw)
{
    const Date date = fromDayNumber(raw);
    return static_cast<size_t>(snprintf(buffer, size, "%04lld-%02u-%02u", static_cast<long long>(date.year), date.month, date.day));
}

/// Writes YYYY-MM-DD HH:MM:SS, with milliseconds if there are any, and the hour in at least \p width digits
static void writeTimestamp(char * buffer, size_t size, uint64_t raw, int width)
{
    const Time time = timeOf(raw);
    size_t at = writeDate(buffer, size, static_cast<int64_t>(raw / msPerDay));
    at += static_cast<size_t>(snprintf(buffer + at, size - at, " %0*u:%02u:%02u", width, time.hour, time.minute, time.second));
    if (time.ms > 0) snprintf(buffer + at, size - at, ".%03u", time.ms);
}

void printDate(int32_t raw)
{
    char text[64];
    writeDate(text, sizeof(text), raw);
    fputs(text, stdout);
}

void printTimestamp(uint64_t raw)
{
    char text[96];
    writeTimestamp(text, sizeof(text), raw, 1);
    fputs(text, stdout);
}

std::string formatDate(uint32_t raw)
{
    char text[64];
    writeDate(text, sizeof(text), raw);
    return text;
}

std::string formatTimestamp(uint64_t raw)
{
    char text[96];
    writeTimestamp(text, sizeof(text), raw, 2);
    return text;
}

void printText(uintptr_t *raw)
{
    uintptr_t startPointer = raw[0];

    if (0 == (startPointer >> (8*sizeof(uintptr_t)-1))) {
        const uint8_t * data = reinterpret_cast<const uint8_t *>(raw);
        size_t len = data[0];
        printf("%.*s",len,&data[1]);
    } else {
        startPointer ^= static_cast<uintptr_t>(1) << (8*sizeof(uintptr_t)-1);
        uintptr_t endPointer = raw[1];
        size_t len = endPointer - startPointer;
        printf("%.*s",len,startPointer);
    }

}
