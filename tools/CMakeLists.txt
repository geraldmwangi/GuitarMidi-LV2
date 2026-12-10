include_directories(${PROJECT_SOURCE_DIR}/core/include)
include_directories(${PROJECT_BINARY_DIR}/core/include)

add_executable(latency_report latency_report.cpp)
target_link_libraries(latency_report PRIVATE guitarmidi_core)

# The audio thread's per-hop cost. It compiles the DSP sources directly instead
# of linking the core, so it can be built and run on a machine (or in a CI job)
# that has no TensorFlow: this is the number that decides whether the audio
# thread has headroom, and it is architecture-specific.
add_executable(filterbank_bench
    filterbank_bench.cpp
    ${PROJECT_SOURCE_DIR}/core/src/filterbank.cpp
    ${PROJECT_SOURCE_DIR}/core/src/fretboardrepresentation.cpp
    ${PROJECT_SOURCE_DIR}/core/src/guitarnote.cpp
    ${PROJECT_SOURCE_DIR}/core/src/guitarstring.cpp)

# Baseline-vs-pull-request performance harnesses (tools/perf/). dsp_bench is
# TensorFlow-free; pipeline_bench drives the whole board.
add_subdirectory(perf)
