# Performance harnesses.
#
# dsp_bench compiles the DSP sources directly, exactly like filterbank_bench,
# so it builds and runs on a machine without TensorFlow (the arm64/embedded
# CI runner). pipeline_bench links the core, because it drives the real board
# with its TFLite interpreter.
#
# Both are also compiled into the *baseline* revision by
# tools/perf/run_ab.py: keep them dependent only on interfaces that predate
# this directory (FretBoardAPI, FilterBank, SpscRingBuffer), or an older
# baseline will no longer build.

add_executable(dsp_bench
    dsp_bench.cpp
    ${PROJECT_SOURCE_DIR}/core/src/filterbank.cpp
    ${PROJECT_SOURCE_DIR}/core/src/fretboardrepresentation.cpp
    ${PROJECT_SOURCE_DIR}/core/src/guitarnote.cpp
    ${PROJECT_SOURCE_DIR}/core/src/guitarstring.cpp)
find_package(Threads REQUIRED)
target_link_libraries(dsp_bench PRIVATE Threads::Threads)

if(TARGET guitarmidi_core)
    add_executable(pipeline_bench pipeline_bench.cpp)
    target_link_libraries(pipeline_bench PRIVATE guitarmidi_core)
endif()
