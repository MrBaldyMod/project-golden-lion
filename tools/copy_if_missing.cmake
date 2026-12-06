# cmake -DSRC=<file> -DDST=<file> -P copy_if_missing.cmake: copies SRC to DST only when DST does not exist
if(NOT EXISTS "${DST}")
    file(COPY_FILE "${SRC}" "${DST}")
    message(STATUS "Wrote ${DST}")
endif()
