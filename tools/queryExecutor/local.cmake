# ---------------------------------------------------------------------------
# SQLPARSER
# ---------------------------------------------------------------------------

# ---------------------------------------------------------------------------
# Files
# ---------------------------------------------------------------------------

file(GLOB_RECURSE SRC_CC "tools/queryExecutor/*.cpp")

# ---------------------------------------------------------------------------
# Libraries
# ---------------------------------------------------------------------------

add_library(queryExecutor STATIC ${SRC_CC})
# the definitions of the build options (INTERVAL_VISIBILITY, BUFFER_MANAGEMENT, ...), which the headers of dblib depend on
target_link_libraries(queryExecutor dblib)
