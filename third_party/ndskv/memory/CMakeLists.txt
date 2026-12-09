# In-memory libndskv implementation, used for local runs and unit tests.
#
# It exports the same NDS::* symbols as libndskv.so, so exactly one of the two may be linked
# into a process. The backend is chosen at configure time through NDS_KV_BACKEND.
add_library(nds_kv_memory SHARED nds_memory.cc)

# nds_interface.h lives one level up and comes from the nds_kv_backend interface target; this
# target only re-exports its own test-helper header (nds_memory.h).
target_include_directories(nds_kv_memory
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_compile_options(nds_kv_memory PRIVATE ${NDS_KV_MEMORY_FLAGS})

set_target_properties(nds_kv_memory PROPERTIES INSTALL_RPATH "$ORIGIN")
