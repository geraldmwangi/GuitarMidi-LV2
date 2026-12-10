include_directories(${PROJECT_SOURCE_DIR}/core/include)
include_directories(${PROJECT_BINARY_DIR}/core/include)
include_directories(${PROJECT_SOURCE_DIR}/ext/zita-resampler-1.11.2/source)

add_executable(test_ringbuffer test_ringbuffer.cpp)
add_test(NAME ringbuffer COMMAND test_ringbuffer)

# The onset/offset level conversion is header-only and needs no TensorFlow.
add_executable(test_level test_level.cpp)
add_test(NAME level COMMAND test_level)

# The frame-assembly test needs no TensorFlow: compile the DSP sources directly.
add_executable(test_filterbank_frame
    test_filterbank_frame.cpp
    ${PROJECT_SOURCE_DIR}/core/src/filterbank.cpp
    ${PROJECT_SOURCE_DIR}/core/src/fretboardrepresentation.cpp
    ${PROJECT_SOURCE_DIR}/core/src/guitarnote.cpp
    ${PROJECT_SOURCE_DIR}/core/src/guitarstring.cpp)
add_test(NAME filterbank_frame COMMAND test_filterbank_frame)

if(WITH_AUDIO_OUTPUT)
    add_executable(test_filterbank_audio
        test_filterbank_audio.cpp
        ${PROJECT_SOURCE_DIR}/core/src/filterbank.cpp
        ${PROJECT_SOURCE_DIR}/core/src/fretboardrepresentation.cpp
        ${PROJECT_SOURCE_DIR}/core/src/guitarnote.cpp
        ${PROJECT_SOURCE_DIR}/core/src/guitarstring.cpp)
    add_test(NAME filterbank_audio COMMAND test_filterbank_audio)
endif()

# Sub-hop onset placement (header-only, no TensorFlow).
add_executable(test_onset test_onset.cpp)
add_test(NAME onset COMMAND test_onset)

# Inference thread policy and its configuration plumbing (header-only).
add_executable(test_inference_threads test_inference_threads.cpp)
add_test(NAME inference_threads COMMAND test_inference_threads)

# The filter-bank bench's audio-thread deadline: p99 of the audio thread's own
# per-hop work above half the block period is a regression. Registered here
# because enable_testing() runs after tools/ is added.
if(TARGET filterbank_bench)
    add_test(NAME filterbank_bench
             COMMAND filterbank_bench --block 256 --hops 1500 --budget-fraction 0.5)
    set_tests_properties(filterbank_bench PROPERTIES TIMEOUT 120)
endif()

# Per-instance logging: needs the core library (it drives two FretBoards).
add_executable(test_logging test_logging.cpp)
target_link_libraries(test_logging PRIVATE guitarmidi_core)
add_test(NAME logging COMMAND test_logging)

# The resampler prefill: needs the core library (zita-resampler, logging).
add_executable(test_resampler_latency test_resampler_latency.cpp)
target_link_libraries(test_resampler_latency PRIVATE guitarmidi_core)
add_test(NAME resampler_latency COMMAND test_resampler_latency)

if(EXISTS ${PROJECT_SOURCE_DIR}/python/neuralnetmodelling/guitarmidi.tflite)
    add_executable(test_pipeline_timing test_pipeline_timing.cpp)
    target_link_libraries(test_pipeline_timing PRIVATE guitarmidi_core)
    target_compile_definitions(test_pipeline_timing PRIVATE
        GUITARMIDI_TEST_MODEL_DIR="${PROJECT_SOURCE_DIR}/python/neuralnetmodelling")
    add_test(NAME pipeline_timing COMMAND test_pipeline_timing)
    set_tests_properties(pipeline_timing PROPERTIES TIMEOUT 240)

    # A minimal LV2 host around the plugin's own shared library. It parses
    # the TTL that matches this build for the port indices and the wrapper's
    # advertised contract.
    if(WITH_AUDIO_OUTPUT)
        set(GUITARMIDI_TEST_TTL "${PROJECT_SOURCE_DIR}/guitarmidi-audiooutput.ttl")
    else()
        set(GUITARMIDI_TEST_TTL "${PROJECT_SOURCE_DIR}/guitarmidi.ttl")
    endif()
    add_executable(test_lv2_wrapper test_lv2_wrapper.cpp)
    target_link_libraries(test_lv2_wrapper PRIVATE guitarmidi)
    target_compile_definitions(test_lv2_wrapper PRIVATE
        GUITARMIDI_TEST_MODEL_DIR="${PROJECT_SOURCE_DIR}/python/neuralnetmodelling"
        GUITARMIDI_TEST_TTL="${GUITARMIDI_TEST_TTL}")
    add_test(NAME lv2_wrapper COMMAND test_lv2_wrapper)
    set_tests_properties(lv2_wrapper PROPERTIES TIMEOUT 120)
else()
    message(STATUS "guitarmidi.tflite not found; skipping the pipeline timing test")
endif()
