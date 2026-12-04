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

static void discardTuple(Native::Sql::SqlTuple *) { }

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

static void handleQuery(Database & db, const std::string & text, bool showTiming)
{
    for (auto & statement : splitStatements(text)) {
        auto start = std::chrono::steady_clock::now();
        std::optional<QueryCompiler::Timing> timing;
        // the runs of \set repeat print the rows of the last one
        const size_t runs = isQuery(statement) ? repeatRuns : 1;
        std::vector<QueryCompiler::Timing> timings;
        try {
            for (size_t r = 0; r < runs; ++r) {
                timing = QueryCompiler::compileAndExecute(statement, db, r + 1 < runs ? reinterpret_cast<void *>(&discardTuple) : nullptr);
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
        if (showTiming) {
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
    }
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
        if (!inString && trimmed.compare(0, 2, "\\i") == 0) {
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
              << "  \\d        List tables\n"
              << "  \\d TABLE  Describe table\n"
              << "  \\b        List branches\n"
              << "  \\store FILE  Store the database with its branches, versions and indexes in FILE\n"
              << "  \\load FILE   Replace the database by the one stored in FILE (also: sql FILE)\n"
              << "  \\timing   Toggle timing display (compilation and execution)\n"
              << "  \\set repeat N        Run each query N times (and show the rows of the last run)\n"
              << "  \\record FILE FIELDS  Append the times of the next statement to the CSV file, after the fields\n";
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
    } else if (command.compare(0, 2, "\\i") == 0) {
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
                db = Snapshot::load(filename);
                std::cout << "Loaded the database from " << filename << std::endl;
            }
        } catch (const std::exception & e) {
            std::cerr << "Error: " << e.what() << std::endl;
        }
    } else if (command.compare(0, 5, "\\set ") == 0) {
        std::istringstream in(command.substr(5));
        std::string name, value;
        in >> name >> value;
        if (name == "repeat" && !value.empty() && std::all_of(value.begin(), value.end(), ::isdigit) && std::stoul(value) > 0) {
            repeatRuns = std::stoul(value);
        } else {
            std::cerr << "Usage: \\set repeat N (N > 0)" << std::endl;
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
        // sql FILE...: load the snapshots, execute the other files and quit, or prompt if there are only snapshots
        bool showTiming = false, scripts = false;
        for (int i = 1; i < argc; ++i) {
            if (Snapshot::isSnapshot(argv[i])) {
                try {
                    db = Snapshot::load(argv[i]);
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
