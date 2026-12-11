// derivation(TABLE (query), lambda (x) (expression)) in FROM: the rows of the query with the partial derivatives of the expression

#pragma once

#include <string>

namespace Derivation {

    /// \returns The SELECT of the rows of \p table with d_<c> for each column \p parameter.c that \p expression uses
    std::string query(const std::string & table, const std::string & parameter, const std::string & expression);

} // end namespace Derivation
