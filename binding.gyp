{
    "targets": [{
        "target_name": "nsfw",
        "defines": [
            "NODE_API_SWALLOW_UNTHROWABLE_EXCEPTIONS"
        ],
        "sources": [
            "src/NSFW.cpp",
            "src/Queue.cpp",
            "src/NativeInterface.cpp",
            "src/FilterPaths.cpp",
            "src/GitRepository.cpp",
            "src/GitignoreRules.cpp",
            "src/PathFilter.cpp",
            "src/SymlinkIndex.cpp"
        ],
        "include_dirs": [
            "includes",
            "<!(node -p \"require('node-addon-api').include_dir\")"
        ],
        "cflags!": ["-fno-exceptions"],
        "cflags_cc!": ["-fno-exceptions"],
        "xcode_settings": {
            "GCC_ENABLE_CPP_EXCEPTIONS": "YES",
            "CLANG_CXX_LIBRARY": "libc++",
        },
        "msvs_settings": {
            "VCCLCompilerTool": { "ExceptionHandling": 1 },
        },
        "conditions": [
            ["OS=='win'", {
                "defines": [
                    "NSFW_TEST_FAULTS_<!(node -p process.env.NSFW_TEST_FAULTS)"
                ],
                "sources": [
                    "src/win32/Controller.cpp",
                    "src/win32/Watcher.cpp"
                ],
                "msvs_settings": {
                    "VCCLCompilerTool": {
                        "DisableSpecificWarnings": [ ]
                    },
                    "VCLinkerTool": {
                        "AdditionalOptions": [ ]
                    }
                }
            }],
            ["OS=='mac'", {
                "cflags+": ["-fvisibility-hidden"],
                "defines": [
                    "NSFW_TEST_SLOW_<!(node -p process.env.NSFW_TEST_SLOW)"
                ],
                "sources": [
                    "src/osx/RunLoop.cpp",
                    "src/osx/FSEventsBarrier.cpp",
                    "src/osx/FSEventsService.cpp",
                    "src/osx/FSEventsContents.cpp"
                ],
                "xcode_settings": {
                    "GCC_SYMBOLS_PRIVATE_EXTERN": "YES", # -fvisibility=hidden
                    # Pinned because common.gypi only sets it when clang==1, and with --nodedir or --dist-url node-gyp
                    # reads clang from the headers' config.gypi (0 for Node 22 and 24), so the same Node built as
                    # gnu++20 or as Apple clang's C++14 default depending on the install route. napi.h needs C++17.
                    "CLANG_CXX_LANGUAGE_STANDARD": "gnu++17", # -std=gnu++17
                    # The oldest macOS the prebuilt binaries load on, which Node 22 needs too. Pinned so it doesn't
                    # depend on the Node headers they are built against.
                    "MACOSX_DEPLOYMENT_TARGET": "11.0", # -mmacosx-version-min=11.0
                },
                "link_settings": {
                    "xcode_settings": {
                        "OTHER_LDFLAGS": [
                            "-framework CoreServices"
                        ],
                        "OTHER_CFLAGS": [
                            "-Wno-unknown-pragmas"
                        ]
                    }
                }
            }],
            ["OS=='linux'", {
                # Node-API marks its registration entry points for export.
                "cflags_cc": ["-fvisibility=hidden", "-fvisibility-inlines-hidden"]
            }],
            ["OS=='linux' or OS=='freebsd'", {
                "defines": [
                    "NSFW_TEST_SLOW_<!(node -p process.env.NSFW_TEST_SLOW)"
                ],
                "sources": [
                    "src/linux/InotifyDispatch.cpp",
                    "src/linux/InotifyEventLoop.cpp",
                    "src/linux/InotifyHub.cpp",
                    "src/linux/InotifyTree.cpp",
                    "src/linux/InotifyService.cpp"
                ],
                "cflags": [
                    "-Wno-unknown-pragmas"
                ]
            }],
            ["OS=='win'", {
                "conditions": [
                    ["target_arch=='x64'", {
                        "VCLibrarianTool": {
                          "AdditionalOptions": [
                            "/MACHINE:X64"
                          ]
                        }
                    }, {
                        "VCLibrarianTool": {
                          "AdditionalOptions": [
                            "/MACHINE:x86"
                          ]
                        }
                    }]
                ]
            }],
            ["OS=='mac' or OS=='linux' or OS=='freebsd'", {
                "defines": [
                    "HAVE_STDDEF_H=1",
                    "HAVE_STDLIB_H=1",
                    "HAVE_UNISTD_H=1"
                ]
            }],
            ["OS=='freebsd'", {
                "variables": {
                    # Only FreeBSD libc provides inotify_add_watch_at. Probe the addon's C++ target and sysroot.
                    "has_system_inotify": "<!(printf '%s\\n' '#include <sys/inotify.h>' 'int main() { return inotify_add_watch_at(-1, -1, \".\", 0); }' | ${CXX_target:-${CXX:-c++}} $CPPFLAGS $CXXFLAGS -x c++ - -o /dev/null $LDFLAGS >/dev/null 2>&1 && echo 1 || echo 0)"
                },
                "conditions": [
                    ["has_system_inotify==0", {
                        "include_dirs": [
                            "/usr/local/include"
                        ],
                        "libraries": [
                            "-L/usr/local/lib",
                            "-linotify"
                        ]
                    }, {
                        "defines": ["NSFW_FREEBSD_SYSTEM_INOTIFY"],
                        # Reject the prebuild at dlopen on systems where libc lacks inotify, so the installer rebuilds.
                        "ldflags": ["-Wl,-z,now"]
                    }]
                ]
            }],
        ]
    }]
}
