RUZINO_ADD_LIB(
    nodes_core
    SHARED
    INC_DIR ${PROJECT_SOURCE_DIR}/include/api ${PROJECT_SOURCE_DIR}/include/Utils
    PUBLIC_LIBS EnTT::EnTT nlohmann_json::nlohmann_json spdlog::spdlog spdlog::spdlog_header_only
    PYTHON_WRAP_DIR python
)

# The public asset API is also used by standalone node hosts.
target_sources(nodes_core PRIVATE include/nodes/core/graph_asset.hpp)
if(MSVC)
    # Public header nodes/core/def/node_diff.hpp uses C++20 __VA_OPT__.
    target_compile_options(nodes_core PUBLIC $<$<COMPILE_LANGUAGE:CXX>:/Zc:preprocessor>)
endif()

# Use the SDK's existing worker pool, with a serial standalone build fallback.
option(RZNODE_USE_TBB "Parallel execution of explicitly safe CPU nodes" ON)
add_library(rznode_schedule INTERFACE)
target_include_directories(rznode_schedule INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(nodes_core PRIVATE "$<BUILD_INTERFACE:rznode_schedule>")
if(RZNODE_USE_TBB AND TARGET TBB::tbb)
    target_link_libraries(rznode_schedule INTERFACE TBB::tbb)
    target_compile_definitions(rznode_schedule INTERFACE RZNODE_USE_TBB=1)
endif()

# Install nodes headers
install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/nodes
    DESTINATION include/nodes
    FILES_MATCHING PATTERN "*.hpp"
)
