//
// Created by Blum Thomas on 2020-06-27.
//

#ifndef PROTODB_TOKENIZER_HPP
#define PROTODB_TOKENIZER_HPP

#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace tardisParser {
    // Define all SQL keywords
    namespace Keyword {
        const std::string Version = "version";

        const std::string Select = "select";
        const std::string From = "from";
        const std::string Where = "where";
        const std::string And = "and";

        const std::string Insert = "insert";
        const std::string Into = "into";
        const std::string Values = "values";

        const std::string Update = "update";
        const std::string Set = "set";

        const std::string Delete = "delete";

        const std::string Create = "create";
        const std::string Table = "table";
        const std::string Not = "not";
        const std::string Null = "null";

        const std::string Branch = "branch";

        const std::string Copy = "copy";
        const std::string With = "with";
        const std::string Format = "format";
        const std::string CSV = "csv";
        const std::string TBL = "tbl";

        const std::string To = "to";

        // branch-aware queries
        const std::string All = "all";
        const std::string Descendants = "descendants";
        const std::string Leaves = "leaves";
        const std::string Of = "of";
        const std::string Group = "group";
        const std::string By = "by";
        const std::string Having = "having";

        // branch lifecycle and branch-local indexes
        const std::string Drop = "drop";
        const std::string Cascade = "cascade";
        const std::string Merge = "merge";
        const std::string Index = "index";
        const std::string On = "on";

        // schema changes in a branch
        const std::string Alter = "alter";
        const std::string Add = "add";
        const std::string Column = "column";
        const std::string Default = "default";

        static std::set<std::string> keywordset = {Version, Select, From, Where, And, Insert, Into, Values, Update, Set, Delete, Create,
                                            Table, Not, Null, Branch, Copy, With, Format, CSV, TBL, To,
                                            All, Descendants, Leaves, Of, Group, By, Having,
                                            Drop, Cascade, Merge, Index, On,
                                            Alter, Add, Column, Default};
    }

    // Define all control symbols
    namespace controlSymbols {
        const std::string separator = ",";

        const std::string openBracket = "(";
        const std::string closeBracket = ")";

        const std::string star = "*";

        // subscripts and array types
        const std::string openSquare = "[";
        const std::string closeSquare = "]";

        static std::set<std::string> controlSymbolSet = { separator, openBracket, closeBracket, star, openSquare, closeSquare };
    }

    enum Type : unsigned int {
        delimiter, controlSymbol, keyword, op, identifier, literal
    };

    struct Token {
        Type type;
        std::string value;
        bool quoted = false; // a string literal, or an identifier in double quotes (never a word of SQL)
        std::string cast;    // the type of a skipped cast of a string literal ('5'::integer)

        Token(Type type, std::string value) : type(type), value(value) {}

        bool hasType(Type _type) const {
            return type == _type;
        }

        bool equalsKeyword(std::string keywordStr) const {
            return (hasType(keyword) && value.compare(keywordStr) == 0);
        }

        bool equalsControlSymbol(std::string symbolStr) const {
            return (hasType(controlSymbol) && value.compare(symbolStr) == 0);
        }
    };

    class Tokenizer {
    public:

        Tokenizer(std::istream &in) : _in(in) {}

        const Token &prev(size_t i = 1);

        const Token &next();

        /// Skips a cast (::type) behind a string literal; \returns the type ("" without a cast)
        std::string skipCast();

        /// Whether casts are tokens (:: and the type, in expressions) rather than skipped
        bool keepCasts(bool keep) { bool previous = _keepCasts; _keepCasts = keep; return previous; }

    private:
        /// Reads an identifier in double quotes; \returns its name
        std::string quotedName();

        std::istream &_in;
        std::vector<Token> _tokens;
        bool _keepCasts = false;
        bool _ended = false; // a comment ran to the end of the input

        /// \returns Whether the text is a number up to the e of its exponent
        static bool isExponent(const std::string & text);

        /// \returns Whether the last token ends an operand (a + or - after it is an operator)
        bool afterOperand() const;

        static bool is_delimiter(Token &tok);

        static bool is_controlSymbol(Token &tok);

        static bool is_keyword(Token &tok);

        static bool is_op(Token &tok);

        static bool is_identifier(Token &tok);

        static bool is_escaped(const std::string &str);

        static std::string unescape(const std::string &str);
    };
}


#endif //PROTODB_TOKENIZER_HPP
