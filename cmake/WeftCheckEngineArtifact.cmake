# Verify libweft-engine.so is present in the Weft build directory where
# libweft.so's $ORIGIN lookup expects it (source build, prebuilt, or skip).
if(NOT EXISTS "${WEFT_ENGINE_LIBRARY}")
    message(FATAL_ERROR
        "weft-engine artifact missing at '${WEFT_ENGINE_LIBRARY}' "
        "(expected libweft-engine.so from the engine build/prebuilt path)")
endif()
message(STATUS "Found libweft-engine.so: ${WEFT_ENGINE_LIBRARY}")
