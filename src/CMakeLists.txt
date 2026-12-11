# platform independent code
set (NSFW_LIBRARY_SOURCES
    Queue.cpp
    NativeInterface.cpp
    FilterPaths.cpp
    GitRepository.cpp
    GitignoreRules.cpp
    PathFilter.cpp
    SymlinkIndex.cpp
)

if (WIN32)
    message (STATUS "compiling windows specific file system service")
    set (NSFW_LIBRARY_SOURCES ${NSFW_LIBRARY_SOURCES}
        win32/Controller.cpp
        win32/Watcher.cpp
    )
endif(WIN32)

if (UNIX)
    if (APPLE)
        message (STATUS "compiling macOS specific file system service")
        set (NSFW_LIBRARY_SOURCES ${NSFW_LIBRARY_SOURCES}
            osx/RunLoop.cpp
            osx/FSEventsBarrier.cpp
            osx/FSEventsService.cpp
        )
    else (APPLE)
        message (STATUS "compiling linux specific file system service")
        set (NSFW_LIBRARY_SOURCES ${NSFW_LIBRARY_SOURCES}
            linux/InotifyDispatch.cpp
            linux/InotifyEventLoop.cpp
            linux/InotifyHub.cpp
            linux/InotifyService.cpp
            linux/InotifyTree.cpp
        )
    endif(APPLE)
endif (UNIX)

set (CMAKE_CXX_STANDARD 17)
set (CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(nsfw STATIC ${NSFW_LIBRARY_SOURCES})
target_include_directories(nsfw PUBLIC ${NSFW_INCLUDE_DIR})

if (CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    include(CheckCXXSymbolExists)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
    check_cxx_symbol_exists(inotify_add_watch_at "sys/inotify.h" NSFW_HAS_LIBC_INOTIFY)
    if (NSFW_HAS_LIBC_INOTIFY)
        target_compile_definitions(nsfw PRIVATE NSFW_FREEBSD_SYSTEM_INOTIFY)
    else()
        find_path(NSFW_INOTIFY_INCLUDE_DIR sys/inotify.h)
        find_library(NSFW_INOTIFY_LIBRARY inotify)
        target_include_directories(nsfw PUBLIC ${NSFW_INOTIFY_INCLUDE_DIR})
        target_link_libraries(nsfw PUBLIC ${NSFW_INOTIFY_LIBRARY})
    endif()
endif()
