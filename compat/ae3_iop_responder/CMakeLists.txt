# Preserve the old file3 protocol implementation as a standalone regression
# reference. It is deliberately NOT linked into the new physical IOP backend.
add_executable(ae3_iop_responder_tests tests.cpp IopSifResponder.cpp)
target_compile_features(ae3_iop_responder_tests PRIVATE cxx_std_20)
target_include_directories(ae3_iop_responder_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
    ${CMAKE_SOURCE_DIR}/ps2xIOP/include)
add_test(NAME ae3_legacy_archive_and_sif_delivery COMMAND ae3_iop_responder_tests)
