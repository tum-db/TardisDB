#include <chrono>
#include <cstdio>
#include <optional>
#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ExecutionEngine/ExecutionEngine.h>
#include <llvm/ExecutionEngine/GenericValue.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Support/ManagedStatic.h>
#include <llvm/Support/TargetSelect.h>

#include "foundations/Database.hpp"
#include "foundations/Snapshot.hpp"
#include "foundations/Wal.hpp"
#include "queryCompiler/queryCompiler.hpp"
#include "runtime/SqlTuple.hpp"
#include <readline/readline.h>
#include <readline/history.h>

/// Ctrl-C discards the line being edited instead of quitting the shell
static void sigintHandler(int)
{
    std::cout << std::endl;
    rl_replace_line("", 0);
    rl_on_new_line();
    rl_redisplay();
}

static std::string trim(const std::string & s)
{
    auto begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return "";
    }
    auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(begin, end - begin + 1);
}

/// Appends a line to the statement text; \returns Whether the text ends a statement, i.e., contains
/// a semicolon outside string literals and -- comments
static bool appendLine(std::string & text, bool & inString, const std::string & line)
{
    bool complete = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (!inString && c == '-' && i + 1 < line.size() && line[i + 1] == '-') {
            break;
        }
        text += c;
        if (c == '\'') {
            inString = !inString;
        } else if (c == ';' && !inString) {
            complete = true;
        }
    }
    text += '\n';
    return complete;
}

/// Splits the text at semicolons outside string literals; each statement keeps its semicolon
static std::vector<std::string> splitStatements(const std::string & text)
{
    std::vector<std::string> statements;
    std::string current;
    bool inString = false;
    for (char c : text) {
        current += c;
        if (c == '\'') {
            inString = !inString;
        } else if (c == ';' && !inString) {
            if (!trim(current).empty() && trim(current) != ";") {
                statements.push_back(trim(current));
            }
            current.clear();
        }
    }
    if (!trim(current).empty()) {
        statements.push_back(trim(current) + ";");
    }
    return statements;
}

/// \set repeat: the runs of each query; \record: the CSV file and the fields of the times of the next statement
static size_t repeatRuns = 1;
static std::string recordFile, recordFields;

/// \returns Whether the statement is a query (which \set repeat runs several times)
static bool isQuery(const std::string & statement)
{
    std::string head;
    for (char c : statement) {
        if (std::isspace(static_cast<unsigned char>(c)) && head.empty()) continue;
        if (!std::isalpha(static_cast<unsigned char>(c)) && c != '(') break;
        head += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (c == '(') break;
    }
    return head == "select" || head == "with" || head == "values" || head == "(";
}

/// Appends the times of the runs (in seconds) to the file of \record: the fields, then least, greatest, median, relative median absolute deviation, mean and deviation
static void appendRecord(const std::vector<QueryCompiler::Timing> & runs)
{
    std::vector<double> execution, compilation;
    for (auto & t : runs) {
        execution.push_back(t.execution / 1000);
        compilation.push_back(t.compilation() / 1000);
    }
    auto median = [](std::vector<double> x) {
        std::sort(x.begin(), x.end());
        const size_t n = x.size();
        return n % 2 ? x[n / 2] : (x[n / 2 - 1] + x[n / 2]) / 2;
    };
    auto statistics = [&](const std::vector<double> & v) {
        const double m = median(v);
        std::vector<double> deviations;
        for (double x : v) deviations.push_back(std::fabs(x - m));
        double mean = 0, square = 0;
        for (double x : v) mean += x / v.size();
        for (double x : v) square += (x - mean) * (x - mean) / v.size();
        std::ostringstream out;
        out << *std::min_element(v.begin(), v.end()) << "," << *std::max_element(v.begin(), v.end()) << "," << m << ","
            << (m != 0 ? median(deviations) / m : 0) << "," << mean << "," << std::sqrt(square);
        return out.str();
    };
    auto list = [](const std::vector<double> & v) {
        std::ostringstream out;
        out << "\"[";
        for (size_t i = 0; i < v.size(); ++i) out << (i ? "," : "") << v[i];
        return out.str() + "]\"";
    };
    const bool exists = std::filesystem::exists(recordFile);
    std::ofstream file(recordFile, std::ios::app);
    if (!file) {
        std::cerr << "Could not open file: " << recordFile << std::endl;
        return;
    }
    if (!exists) {
        const size_t fields = static_cast<size_t>(std::count(recordFields.begin(), recordFields.end(), ',')) + 1;
        file << "timestamp";
        for (size_t f = 1; f <= fields; ++f) file << ",field" << f;
        file << ",version,compilation_time,execution_time,execution_time_min,execution_time_max,execution_time_median,execution_time_rel_mad,"
                "execution_time_mean,execution_time_sdev,compilation_time_min,compilation_time_max,compilation_time_median,compilation_time_rel_mad,"
                "compilation_time_mean,compilation_time_sdev,execution_times,compilation_times,perf_counters,scale,ipc,cpus,ghz,traces,db_state\n";
    }
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const long millis = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
    char stamp[64];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", std::localtime(&seconds));
    std::ostringstream line;
    line.precision(6);
    line << stamp << "." << std::setfill('0') << std::setw(3) << millis << std::setfill(' ') << "," << recordFields << ",tardisdb,"
         << *std::min_element(compilation.begin(), compilation.end()) << "," << *std::min_element(execution.begin(), execution.end()) << ","
         << statistics(execution) << "," << statistics(compilation) << "," << list(execution) << "," << list(compilation)
         << ",\"{}\",nan,nan,nan,nan,\"[]\",\"{\"\"repeat\"\":\"\"" << runs.size() << "\"\"}\"\n";
    file << line.str();
}

/// \o: where the rows go (a file, or the terminal); \t: the column names and the number of rows with the rows (the default), or only the rows; \r: the file of the times of every statement
static std::ofstream outputFile;
static std::ostream * output = &std::cout;
static bool rowsOnly = false;
static std::string timesFile;

/// \set NAME VALUE: the variables, which :NAME (and :'NAME', quoted) in a statement stand for
static std::map<std::string, std::string> variables;

/// \returns The statement with the variables in place of :NAME and :'NAME' outside string literals (not of ::type)
static std::string interpolate(const std::string & statement)
{
    if (variables.empty()) return statement;
    std::string out;
    bool inString = false;
    for (size_t i = 0; i < statement.size(); ++i) {
        const char c = statement[i];
        if (c == '\'') inString = !inString;
        if (inString || c != ':' || (i > 0 && statement[i - 1] == ':') || (i + 1 < statement.size() && statement[i + 1] == ':')) {
            out += c;
            continue;
        }
        const bool quoted = i + 1 < statement.size() && statement[i + 1] == '\'';
        size_t start = i + (quoted ? 2 : 1), end = start;
        while (end < statement.size() && (std::isalnum(static_cast<unsigned char>(statement[end])) || statement[end] == '_')) ++end;
        auto variable = variables.find(statement.substr(start, end - start));
        if (end == start || variable == variables.end() || (quoted && (end >= statement.size() || statement[end] != '\''))) {
            out += c;
            continue;
        }
        if (quoted) {
            out += '\'';
            for (char v : variable->second) out += (v == '\'') ? std::string("''") : std::string(1, v);
            out += '\'';
            ++end;
        } else {
            out += variable->second;
        }
        i = end - 1;
    }
    return out;
}

/// \returns The text as a field of a CSV file
static std::string csvField(const std::string & text)
{
    std::string out = "\"";
    for (char c : text) out += (c == '"') ? std::string("\"\"") : std::string(1, c);
    return out + "\"";
}

/// Appends the times of a statement to the file of \r
static void recordTimes(const std::string & statement, uint64_t rows, const QueryCompiler::Timing & timing)
{
    const bool exists = std::filesystem::exists(timesFile);
    std::ofstream file(timesFile, std::ios::app);
    if (!file) {
        std::cerr << "Could not open file: " << timesFile << std::endl;
        return;
    }
    if (!exists) file << "timestamp,statement,rows,compilation_time,execution_time\n";
    const std::time_t now = std::time(nullptr);
    char stamp[64];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    file << stamp << "," << csvField(statement) << "," << rows << "," << timing.compilation() / 1000 << "," << timing.execution / 1000 << "\n";
}

/// \returns The separator of the fields of a row: a tab, or the variable fieldsep (\set fieldsep ,), in which \t is a tab
static std::string fieldSeparator()
{
    auto found = variables.find("fieldsep");
    if (found == variables.end() || found->second.empty()) return "\t";
    return found->second == "\\t" ? "\t" : found->second;
}

/// The rows of a statement on the output (\o), their fields separated by tabs, with the column names and their number unless only the rows are shown (\t)
struct RowPrinter {
    bool show = true;     // of the last run of \set repeat
    bool plan = false;    // EXPLAIN: the text of the plan
    bool header = false;  // the column names were shown
    std::mutex mutex;

    void describe(const QueryCompiler::StatementResult & result)
    {
        plan = result.tag == "EXPLAIN";
        if (!show || rowsOnly || plan || !result.returnsRows) return;
        const std::string separator = fieldSeparator();
        std::string names;
        for (size_t i = 0; i < result.columnNames.size(); ++i) names += (i ? separator : "") + result.columnNames[i];
        *output << names << "\n";
        header = true;
    }

    void print(Native::Sql::SqlTuple * tuple)
    {
        if (!show) return;
        std::string line;
        if (plan) {
            line = Native::Sql::toString(*tuple->values[0]);
        } else {
            const std::string separator = fieldSeparator();
            for (size_t i = 0; i < tuple->values.size(); ++i) line += (i ? separator : "") + Native::Sql::toString(*tuple->values[i]);
        }
        std::lock_guard<std::mutex> lock(mutex);
        *output << line << "\n";
    }

    void finish(const QueryCompiler::StatementResult & result)
    {
        if (header) *output << "(" << result.rows << (result.rows == 1 ? " row)" : " rows)") << "\n";
        output->flush();
    }
};

static void printTiming(const std::optional<QueryCompiler::Timing> & timing, std::chrono::steady_clock::time_point start)
{
    auto end = std::chrono::steady_clock::now();
    const double total = std::chrono::duration<double, std::milli>(end - start).count();
    char line[256];
    if (timing) {
        // compilation: parsing, analysis, translation into LLVM IR and LLVM; execution: the rest
        std::snprintf(line, sizeof(line), "Time: %.3f ms (compilation %.3f ms: parsing %.3f, analysis %.3f, translation %.3f, "
                      "LLVM %.3f; execution %.3f ms)", total, timing->compilation(), timing->parsing, timing->analysis,
                      timing->translation, timing->llvm, timing->execution);
    } else {
        std::snprintf(line, sizeof(line), "Time: %.3f ms", total);
    }
    std::cout << line << std::endl;
}

/// \returns Whether the statement is SET, which compileAndExecute() handles
static bool isSet(const std::string & statement)
{
    size_t first = statement.find_first_not_of(" \t\r\n");
    if (first == std::string::npos || statement.size() < first + 4) return false;
    std::string head = statement.substr(first, 4);
    std::transform(head.begin(), head.end(), head.begin(), ::tolower);
    return head == "set " || head == "set\t" || head == "set\n";
}

static void handleQuery(Database & db, const std::string & text, bool showTiming)
{
    for (auto & spelled : splitStatements(text)) {
        const std::string statement = interpolate(spelled);
        auto start = std::chrono::steady_clock::now();
        std::optional<QueryCompiler::Timing> timing;
        // the runs of \set repeat print the rows of the last one
        const size_t runs = isQuery(statement) ? repeatRuns : 1;
        std::vector<QueryCompiler::Timing> timings;
        uint64_t rows = 0;
        try {
            for (size_t r = 0; r < runs; ++r) {
                if (isSet(statement)) {
                    timing = QueryCompiler::compileAndExecute(statement, db, nullptr);
                } else {
                    RowPrinter printer;
                    printer.show = r + 1 == runs;
                    auto result = QueryCompiler::execute(statement, db, "master", [&](Native::Sql::SqlTuple * tuple) { printer.print(tuple); },
                                                         [&](const QueryCompiler::StatementResult & described) { printer.describe(described); });
                    printer.finish(result);
                    timing = result.timing;
                    rows = result.rows;
                }
                timings.push_back(*timing);
            }
        } catch (const std::exception & e) {
            std::cerr << "Error: " << e.what() << std::endl;
        }
        if (!recordFile.empty()) {
            if (timings.size() == runs) appendRecord(timings);
            recordFile.clear();
            recordFields.clear();
        }
        if (!timesFile.empty() && timings.size() == runs) recordTimes(statement, rows, timings.back());
        if (showTiming) printTiming(timing, start);
    }
}

/// \ip, \ipa, \ipe: the plan in the JSON file runs as it is; its rows are shown, or its number of rows and times, or the plan as it ran with the rows of each operator
static void executePlanFile(Database & db, const std::string & filename, const std::string & mode, bool showTiming)
{
    std::ifstream file(filename, std::ios::binary);
    if (!file) {
        std::cerr << "Could not open file: " << filename << std::endl;
        return;
    }
    std::stringstream json;
    json << file.rdbuf();
    auto start = std::chrono::steady_clock::now();
    std::optional<QueryCompiler::Timing> timing;
    try {
        RowPrinter printer;
        printer.show = mode != "a";
        auto result = QueryCompiler::executePlan(json.str(), db, [&](Native::Sql::SqlTuple * tuple) { printer.print(tuple); },
                                                 [&](const QueryCompiler::StatementResult & described) { printer.describe(described); }, mode == "e");
        printer.finish(result);
        timing = result.timing;
        if (mode == "a") {
            char line[256];
            std::snprintf(line, sizeof(line), "%llu %s; compilation %.3f ms (parsing %.3f, analysis %.3f, translation %.3f, LLVM %.3f), execution %.3f ms",
                          static_cast<unsigned long long>(result.rows), result.rows == 1 ? "row" : "rows", timing->compilation(), timing->parsing,
                          timing->analysis, timing->translation, timing->llvm, timing->execution);
            *output << line << std::endl;
        }
        if (!timesFile.empty()) recordTimes("\\ip" + mode + " " + filename, result.rows, *timing);
    } catch (const std::exception & e) {
        std::cerr << "Error: " << e.what() << std::endl;
    }
    if (showTiming) printTiming(timing, start);
}

static bool handleBackslash(std::unique_ptr<Database> & db, const std::string & command, bool & showTiming);

/// \returns Whether the file asked to quit
static bool executeFile(std::unique_ptr<Database> & db, const std::string & filename, bool & showTiming)
{
    std::ifstream file(filename);
    if (!file.is_open()) {
        std::cerr << "Could not open file: " << filename << std::endl;
        return false;
    }
    std::string text, line;
    bool inString = false;
    while (std::getline(file, line)) {
        std::string trimmed = trim(line);
        if (!inString && trim(text).empty() && (trimmed == "quit" || trimmed == "exit")) {
            return true;
        }
        if (!inString && (trimmed == "\\i" || trimmed.compare(0, 3, "\\i ") == 0)) {
            // run what precedes the inclusion, then the included file relative to this one
            handleQuery(*db, text, showTiming);
            text.clear();
            std::filesystem::path included(trim(trimmed.substr(2)));
            if (included.is_relative()) {
                included = std::filesystem::path(filename).parent_path() / included;
            }
            if (executeFile(db, included.string(), showTiming)) {
                return true;
            }
            continue;
        }
        if (!inString && trim(text).empty() && !trimmed.empty() && trimmed[0] == '\\') {
            if (handleBackslash(db, trimmed, showTiming)) {
                return true;
            }
            continue;
        }
        if (appendLine(text, inString, line)) {
            handleQuery(*db, text, showTiming);
            text.clear();
        }
    }
    if (!trim(text).empty()) {
        handleQuery(*db, text, showTiming);
    }
    return false;
}

static void printHelp()
{
    std::cout << "Statements end with ';' and may span several lines.\n"
              << "Backslash commands:\n"
              << "  \\q        Quit (also: quit, Ctrl-D)\n"
              << "  \\?        Show this help\n"
              << "  \\i FILE   Execute SQL from file\n"
              << "  \\ip FILE  Execute the JSON plan in FILE (EXPLAIN (VERBOSE, FORMAT JSON) output)\n"
              << "  \\ipa FILE Run the JSON plan and report its rows and times\n"
              << "  \\ipe FILE EXPLAIN ANALYZE of the JSON plan\n"
              << "  \\d        List tables\n"
              << "  \\d TABLE  Describe table\n"
              << "  \\b        List branches\n"
              << "  \\store FILE  Store the database with its branches, versions and indexes in FILE\n"
              << "  \\load FILE   Replace the database by the one stored in FILE (also: sql FILE); with -D, a checkpoint of it\n"
              << "  \\timing   Toggle timing display (compilation and execution)\n"
              << "  \\o FILE   Send query results to FILE; \\o alone back to the terminal\n"
              << "  \\t [on|off]  Rows only (no header, no row count); off by default\n"
              << "  \\set fieldsep SEP  Separate the fields of rows by SEP instead of a tab\n"
              << "  \\r FILE   Record the times of every statement in FILE (CSV); \\r alone stops\n"
              << "  \\set NAME VALUE  Set a variable, which :NAME (or :'NAME', quoted) in statements stands for; \\set alone lists them\n"
              << "  \\set repeat N        Run each query N times (and show the rows of the last run)\n"
              << "  \\record FILE FIELDS  Append the times of the next statement to the CSV file, after the fields\n"
              << "EXPLAIN [ANALYZE] [VERBOSE] query  The plan as JSON (ANALYZE also runs the query and reports the rows of each operator\n"
              << "            and its times; VERBOSE adds the outputs of each operator, aggregates and window functions with their names,\n"
              << "            the buffers of hash joins, and ORDER BY and LIMIT, so that \\ip executes the plan)\n";
}

static void listTables(Database & db)
{
    std::vector<std::string> names;
    for (auto & table : db.getTables()) {
        names.push_back(table.first);
    }
    if (names.empty()) {
        std::cout << "No tables." << std::endl;
        return;
    }
    std::sort(names.begin(), names.end());
    std::cout << "Tables:" << std::endl;
    for (auto & name : names) {
        size_t size = db.getTable(name)->size();
        std::cout << "  " << name << " (" << size << (size == 1 ? " tuple)" : " tuples)") << std::endl;
    }
}

static void describeTable(Database & db, const std::string & name)
{
    Table * table = db.getTable(name);
    if (table == nullptr) {
        std::cerr << "Table not found: " << name << std::endl;
        return;
    }
    std::cout << "Table: " << name << std::endl;
    for (auto & column : table->getColumnNames()) {
        auto type = table->getCI(column)->type;
        std::cout << "  " << column << " : " << Sql::getName(type) << (type.nullable ? " (nullable)" : "") << std::endl;
    }
}

static void listBranches(Database & db)
{
    std::vector<const Branch *> branches;
    for (auto & branch : db._branches) {
        branches.push_back(branch.second.get());
    }
    std::sort(branches.begin(), branches.end(), [](auto * a, auto * b) { return a->id < b->id; });
    std::cout << "Branches:" << std::endl;
    for (auto * branch : branches) {
        std::cout << "  " << branch->name;
        if (branch->id == master_branch_id) {
            std::cout << " (root, also: main)";
        } else if (db._branches.count(branch->parent_id) > 0) {
            std::cout << " (from " << db._branches.at(branch->parent_id)->name << ")";
        }
        std::cout << std::endl;
    }
}

/// \returns Whether the shell should quit
static bool handleBackslash(std::unique_ptr<Database> & db, const std::string & command, bool & showTiming)
{
    if (command == "\\q") {
        return true;
    } else if (command == "\\?") {
        printHelp();
    } else if (command.compare(0, 4, "\\ipa") == 0 || command.compare(0, 4, "\\ipe") == 0 || command.compare(0, 3, "\\ip") == 0) {
        const std::string mode = (command.size() > 3 && (command[3] == 'a' || command[3] == 'e')) ? command.substr(3, 1) : "";
        const std::string filename = trim(command.substr(3 + mode.size()));
        if (filename.empty()) {
            std::cerr << "Usage: \\ip" << mode << " FILE" << std::endl;
        } else {
            executePlanFile(*db, filename, mode, showTiming);
        }
    } else if (command == "\\o" || command.compare(0, 3, "\\o ") == 0) {
        const std::string filename = trim(command.substr(2));
        output = &std::cout;
        if (outputFile.is_open()) outputFile.close();
        if (!filename.empty()) {
            outputFile.open(filename, std::ios::trunc);
            if (outputFile) output = &outputFile;
            else std::cerr << "Could not open file: " << filename << std::endl;
        }
    } else if (command == "\\t" || command.compare(0, 3, "\\t ") == 0) {
        const std::string value = trim(command.substr(2));
        if (value.empty()) rowsOnly = !rowsOnly;
        else if (value == "on") rowsOnly = true;
        else if (value == "off") rowsOnly = false;
        else std::cerr << "Usage: \\t [on|off]" << std::endl;
        std::cout << "Tuples only is " << (rowsOnly ? "on" : "off") << "." << std::endl;
    } else if (command == "\\r" || command.compare(0, 3, "\\r ") == 0) {
        timesFile = trim(command.substr(2));
        if (!timesFile.empty()) std::cout << "Recording the times of the statements in " << timesFile << "." << std::endl;
    } else if (command == "\\i" || command.compare(0, 3, "\\i ") == 0) {
        std::string filename = trim(command.substr(2));
        if (filename.empty()) {
            std::cerr << "Usage: \\i FILE" << std::endl;
        } else {
            return executeFile(db, filename, showTiming);
        }
    } else if (command == "\\d") {
        listTables(*db);
    } else if (command.compare(0, 3, "\\d ") == 0) {
        describeTable(*db, trim(command.substr(2)));
    } else if (command == "\\b") {
        listBranches(*db);
    } else if (command.compare(0, 6, "\\store") == 0 || command.compare(0, 5, "\\load") == 0) {
        const bool store = command[1] == 's';
        const std::string filename = trim(command.substr(store ? 6 : 5));
        if (filename.empty()) {
            std::cerr << "Usage: " << (store ? "\\store" : "\\load") << " FILE" << std::endl;
            return false;
        }
        try {
            if (store) {
                Snapshot::store(*db, filename);
                std::cout << "Stored the database in " << filename << std::endl;
            } else {
                auto loaded = Snapshot::load(filename);
                Wal::replace(*db, *loaded); // in a data directory: the checkpoint of the loaded database
                db = std::move(loaded);
                std::cout << "Loaded the database from " << filename << std::endl;
            }
        } catch (const std::exception & e) {
            std::cerr << "Error: " << e.what() << std::endl;
        }
    } else if (command == "\\set") {
        for (auto & [name, value] : variables) std::cout << name << " = '" << value << "'" << std::endl;
    } else if (command.compare(0, 5, "\\set ") == 0) {
        std::istringstream in(command.substr(5));
        std::string name, value;
        in >> name;
        std::getline(in, value);
        value = trim(value);
        if (name.empty() || !std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; })) {
            std::cerr << "Usage: \\set NAME VALUE" << std::endl;
        } else if (name == "repeat") {
            if (!value.empty() && std::all_of(value.begin(), value.end(), ::isdigit) && std::stoul(value) > 0) {
                repeatRuns = std::stoul(value);
            } else {
                std::cerr << "Usage: \\set repeat N (N > 0)" << std::endl;
            }
        } else {
            try {
                // also a setting of the compiler (enable_hashjoin, alter_column_type, ...)
                QueryCompiler::setSetting(name, value);
                variables[name] = value;
            } catch (const std::exception & e) {
                std::cerr << "Error: " << e.what() << std::endl;
            }
        }
    } else if (command.compare(0, 8, "\\record ") == 0) {
        std::istringstream in(command.substr(8));
        in >> recordFile;
        std::getline(in, recordFields);
        recordFields = trim(recordFields);
        if (recordFile.empty()) std::cerr << "Usage: \\record FILE FIELDS" << std::endl;
    } else if (command == "\\timing") {
        showTiming = !showTiming;
        std::cout << "Timing is " << (showTiming ? "on" : "off") << "." << std::endl;
    } else {
        std::cerr << "Unknown command: " << command << std::endl;
        std::cerr << "Type \\? for help." << std::endl;
    }
    return false;
}

static void addHistory(const std::string & entry)
{
    HIST_ENTRY * last = history_get(history_base + history_length - 1);
    if (last != nullptr && entry == last->line) {
        return;
    }
    add_history(entry.c_str());
    add_history_time(("#" + std::to_string(std::time(nullptr))).c_str());
}

static void prompt(std::unique_ptr<Database> & db)
{
    bool showTiming = false;

    struct sigaction action = {};
    action.sa_handler = sigintHandler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);

    using_history();
    // timestamps separate the entries in the history file, so statements over several lines stay one entry
    history_write_timestamps = 1;
    history_multiline_entries = 1;
    std::string historyFile;
    if (const char * home = std::getenv("HOME")) {
        historyFile = std::string(home) + "/.tardisdb_history";
        read_history(historyFile.c_str());
    }

    while (true) {
        char * line = readline("sql> ");
        if (line == nullptr) { // Ctrl-D
            std::cout << std::endl;
            break;
        }
        std::string input = trim(line);
        free(line);
        if (input.empty()) {
            continue;
        }
        if (input == "quit" || input == "exit") {
            break;
        }
        if (input[0] == '\\') {
            addHistory(input);
            if (handleBackslash(db, input, showTiming)) {
                break;
            }
            continue;
        }

        // read until a line ends the statement; the history keeps the statement as one entry
        std::string text, entry = input;
        bool inString = false;
        bool complete = appendLine(text, inString, input);
        while (!complete) {
            char * continuation = readline("  -> ");
            if (continuation == nullptr) {
                break;
            }
            std::string next(continuation);
            free(continuation);
            entry += "\n" + next;
            complete = appendLine(text, inString, next);
        }
        addHistory(entry);
        handleQuery(*db, text, showTiming);
    }

    if (!historyFile.empty()) {
        write_history(historyFile.c_str());
        history_truncate_file(historyFile.c_str(), 1000);
    }
}

int main(int argc, char * argv[])
{
    // necessary for the LLVM JIT compiler
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::InitializeNativeTargetAsmParser();

    {
        auto db = std::make_unique<Database>();
        // sql [-D DIR] FILE...: open the data directory, load the snapshots, execute the other files and quit, or prompt if there are only snapshots
        bool showTiming = false, scripts = false;
        for (int i = 1; i < argc; ++i) {
            if (std::string(argv[i]) == "-D") {
                if (i + 1 == argc) {
                    std::cerr << "usage: " << argv[0] << " [-D DIRECTORY] [FILE...]" << std::endl;
                    return 1;
                }
                try {
                    db = Wal::open(argv[++i]);
                } catch (const std::exception & e) {
                    std::cerr << "Error: " << e.what() << std::endl;
                    return 1;
                }
            } else if (Snapshot::isSnapshot(argv[i])) {
                try {
                    auto loaded = Snapshot::load(argv[i]);
                    Wal::replace(*db, *loaded);
                    db = std::move(loaded);
                } catch (const std::exception & e) {
                    std::cerr << "Error: " << e.what() << std::endl;
                    return 1;
                }
            } else {
                scripts = true;
                if (executeFile(db, argv[i], showTiming)) break;
            }
        }
        if (!scripts) {
            prompt(db);
        }
    }

    llvm::llvm_shutdown();

    return 0;
}
