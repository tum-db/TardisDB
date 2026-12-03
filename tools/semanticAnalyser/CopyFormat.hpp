// The text formats of COPY: reading and writing records

#pragma once

#include <cstdint>
#include <fstream>
#include <istream>
#include <string>
#include <vector>

#include "runtime/SqlTuple.hpp"

namespace semanticalAnalysis {
    struct CopyStatement;

    /// A format of COPY with its options: text, as PostgreSQL's (tabs between fields, backslash escapes, \N for
    /// NULL), csv, as PostgreSQL's CSV (fields in quotes may hold the delimiter, the quote and line breaks; a
    /// quote within quotes is preceded by the escape character), or tbl, the format of the TPC-H tools (fields
    /// separated by '|', without quotes; a line may end with the delimiter)
    struct CopyFormat {
        bool csv = true;
        bool text = false;
        bool header = false; // the first line names the columns
        char delimiter = ',';
        char quote = '"';
        char escape = '"';
        std::string null;    // an unquoted field with this text is NULL in a nullable column

        /// \throws semantic_sql_error if the options do not fit the format
        explicit CopyFormat(const CopyStatement & stmt);
    };

    /// A field of a record; a quoted field is never NULL
    struct CopyField {
        std::string value;
        bool quoted = false;
    };

    /// Bytes of the file per piece that a worker of COPY FROM reads
    extern size_t copyChunkBytes;

    /// A piece of the file of COPY FROM that holds whole records
    struct CopyChunk {
        size_t begin;
        size_t end;
        uint64_t lines; // before the piece
    };

    /// \returns The pieces of about \p bytes of \p data, cut between records, up to the end marker \. of the text format
    std::vector<CopyChunk> splitRecords(const std::string & data, const CopyFormat & format, size_t bytes);

    /// Reads the records of a file of COPY FROM, one at a time
    class CopyReader {
    public:
        /// \p lines counts the lines of the file before \p in
        CopyReader(std::istream & in, const CopyFormat & format, uint64_t lines = 0) : _in(in), _format(format), _lines(lines) { }

        /// Reads the next record into \p fields
        /// \returns false at the end of the input
        bool next(std::vector<CopyField> & fields);

        /// \returns The line (counted from 1) where the record read last starts
        uint64_t line() const { return _recordLine; }

    private:
        std::istream & _in;
        const CopyFormat & _format;
        std::string _line;
        uint64_t _lines = 0;
        uint64_t _recordLine = 0;
    };

    /// Writes the tuples of COPY TO into its file
    class CopyWriter {
    public:
        /// Opens (and truncates) the file and writes the names of the columns if the format has a header
        CopyWriter(const std::string & path, const CopyFormat & format, const std::vector<std::string> & columnNames);

        void write(const Native::Sql::SqlTuple & tuple);

        /// Writes what is buffered
        /// \throws semantic_sql_error if writing failed
        void finish();

    private:
        std::string _path;
        CopyFormat _format;
        std::vector<std::string> _columnNames;
        std::ofstream _out;
        std::string _record;

        void field(const std::string & value, bool isNull, size_t column);
    };
}
