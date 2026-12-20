# Verify the box64 ExternalProject emitted libweft-engine.so into the Weft
# build directory where libweft.so's $ORIGIN lookup expects it.
if(NOT EXISTS "${WEFT_ENGINE_LIBRARY}")
    message(FATAL_ERROR
        "libweft-engine.so was not produced at '${WEFT_ENGINE_LIBRARY}' "
        "(box64 weft-engine build did not emit the expected artifact)")
endif()
message(STATUS "Found libweft-engine.so: ${WEFT_ENGINE_LIBRARY}")
