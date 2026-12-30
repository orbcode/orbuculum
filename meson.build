project('orbuculum', 'c', version:'2.3.0', meson_version: '>=0.63')

uicolours_default = declare_dependency(compile_args: ['-include', 'uicolours_default.h'])

cc = meson.get_compiler('c')

sockets = declare_dependency(
    dependencies: host_machine.system() == 'windows' ? [cc.find_library('ws2_32')] : []
)

# Include general dependencies
dependencies = [
    uicolours_default,
]

incdirs = include_directories(['Inc', 'Inc/external'])
cc = meson.get_compiler('c')

if host_machine.system() == 'windows'
    winsock2 = cc.find_library('ws2_32')
    dependencies += [
        winsock2
    ]
elif host_machine.system() == 'darwin'
    add_project_arguments('-DOSX', language: 'c')
elif host_machine.system() == 'freebsd'
    add_project_arguments('-DFREEBSD', language: 'c')
    add_project_arguments('-ggdb', language: 'c')
    add_project_arguments('-D_GNU_SOURCE', language: 'c')
else
    add_project_arguments('-DLINUX', language: 'c')
    add_project_arguments('-ggdb', language: 'c')
    add_project_arguments('-D_GNU_SOURCE', language: 'c')

    install_data('Support/60-orbcode.rules', install_dir : 'lib/udev/rules.d')
    install_data('Support/gdbtrace.init', install_dir : 'share/orbcode')
endif

add_project_arguments('-DSCREEN_HANDLING', language: 'c')
add_project_arguments('-Wno-error=deprecated-declarations', language: 'c')
add_project_arguments(['-include', 'uicolours_default.h'], language: 'c')

libdwarf = subproject('libdwarf', default_options: ['werror=true']).get_variable('libdwarf')

# C++ names are demangled by the C++ runtime, if there is one to be had. It is done without if not.
loadelf_deps = []
foreach l : ['stdc++', 'c++abi', 'c++']
    cxxabi = cc.find_library(l, required: false)
    if loadelf_deps.length() == 0 and cxxabi.found() and cc.has_function('__cxa_demangle', dependencies: cxxabi)
        loadelf_deps += declare_dependency(dependencies: cxxabi, compile_args: ['-DHAVE_CXA_DEMANGLE'])
    endif
endforeach

libcapstone = dependency('capstone', version: '>=4', required: false)
if not libcapstone.found()
    libcapstone = disabler()
endif

libSDL2 = dependency('SDL2', required: false)
if not libSDL2.found()
    libSDL2 = disabler()
endif

# What it takes to read an image; anything built with Src/loadelf.c needs these
elf_deps = [
    libdwarf,
    dependency('libelf'),
    loadelf_deps,
]

libusb_dep = [dependency('libusb-1.0')]
orbuculum_deps = [
    dependencies,
    libusb_dep,
    dependency('threads'),
]

orbcat_deps = [
    dependencies,
]

orbtop_deps = [
    dependencies,
    elf_deps,
]

orbdump_deps = [
    dependencies,
]

orbstat_deps = [
    dependencies,
    elf_deps,
]

orbmortem_deps = [
    dependencies,
    elf_deps,
    dependency('ncurses', 'ncursesw'),
    libcapstone,
]

orbprofile_deps = [
    dependencies,
    elf_deps,
    dependency('threads'),
]

orbtrace_deps = [
    dependencies,
    libusb_dep,
]

orbzmq_deps = [
    dependencies,
    dependency('libzmq'),
]

orblcd_deps = [
    dependencies,
    libSDL2,
]

if host_machine.system() == 'windows'
    stream_src = [
        'Src/stream_win32.c',
        'Src/stream_file_win32.c',
        'Src/stream_socket_win32.c',
    ]
else
    stream_src = [
        'Src/stream_file_posix.c',
        'Src/stream_socket_posix.c',
    ]
endif

if host_machine.system() == 'windows'
    subdir('win32')
endif

git_version_info_h = vcs_tag(
    command: ['git', 'describe', '--tags', '--always', '--dirty'],
    input: 'Inc/git_version_info.h.in',
    output: 'git_version_info.h',
)

liborb = library('orb',
    sources: [
        'Src/itmDecoder.c',
        'Src/tpiuDecoder.c',
        'Src/msgDecoder.c',
        'Src/cobs.c',
        'Src/oflow.c',
        'Src/msgSeq.c',
        'Src/traceDecoder_etm35.c',
        'Src/traceDecoder_etm4.c',
        'Src/traceDecoder_mtb.c',
        'Src/traceDecoder.c',
        'Src/generics.c',
    'Src/readsource.c'
    ] + stream_src,
    include_directories: incdirs,
    dependencies: sockets,
    soversion: meson.project_version(),
    install: true,
)

executable('orbuculum',
    sources: [
        'Src/orbuculum.c',
        'Src/nwclient.c',
        'Src/orbtraceIf.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbuculum_deps,
    link_with: liborb,
    install: true,
)

executable('orbcat',
    sources: [
        'Src/orbcat.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbcat_deps,
    link_with: liborb,
    install: true,
)

orbtop = executable('orbtop',
    sources: [
        'Src/orbtop.c',
        'Src/symbols.c',
        'Src/loadelf.c',
        'Src/external/cJSON.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbtop_deps,
    link_with: liborb,
    install: true,
)

executable('orbdump',
    sources: [
        'Src/orbdump.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbdump_deps,
    link_with: liborb,
    install: true,
)

orbstat = executable('orbstat',
    sources: [
        'Src/orbstat.c',
        'Src/symbols.c',
        'Src/loadelf.c',
        'Src/ext_fileformats.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbstat_deps,
    link_with: liborb,
    install: true,
)

orbmortem = executable('orbmortem',
    sources: [
        'Src/orbmortem.c',
        'Src/loadelf.c',
        'Src/loadelf_disassemble.c',
        'Src/sio.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbmortem_deps,
    link_with: liborb,
    install: true,
)

executable('orbprofile',
    sources: [
        'Src/orbprofile.c',
        'Src/symbols.c',
        'Src/loadelf.c',
        'Src/ext_fileformats.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbprofile_deps,
    link_with: liborb,
    install: true,
)

executable('orbtrace',
    sources: [
        'Src/orbtrace.c',
        'Src/orbtraceIf.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbtrace_deps,
    link_with: liborb,
    install: true,
)

executable('orbzmq',
    sources: [
        'Src/orbzmq.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orbzmq_deps,
    link_with: liborb,
    install: true,
)

executable('orblcd',
    sources: [
        'Src/orblcd.c',
        git_version_info_h,
    ],
    include_directories: incdirs,
    dependencies: orblcd_deps,
    link_with: liborb,
    install: true,
)

test_etm4 = executable('test_etm4',
    sources: ['Tests/test_etm4.c'],
    include_directories: incdirs,
    link_with: liborb,
)
test('etm4-packet-decoder', test_etm4)

test_etm35 = executable('test_etm35',
    sources: ['Tests/test_etm35.c'],
    include_directories: incdirs,
    link_with: liborb,
)
test('etm35-packet-decoder', test_etm35)

# Dumps the instruction classification and symbol tables that orbmortem works from, for the tests below
disclass = executable('disclass',
    sources: [
        'Tests/orbmortem/tools/disclass.c',
        'Src/loadelf.c',
        'Src/loadelf_disassemble.c',
    ],
    include_directories: incdirs,
    dependencies: dependencies + elf_deps + [
        libcapstone,
    ],
    link_with: liborb,
)

# orbmortem tests. See Tests/orbmortem/README.md for what each of these is, and for how to make new captures.
python3 = find_program('python3', required: false)

if python3.found()
    orbmortem_test_dir = meson.current_source_dir() / 'Tests' / 'orbmortem'
    orbmortem_data_dir = orbmortem_test_dir / 'data'

    # 1: Traces captured from real hardware running the flow test image (Tests/orbmortem/target), in a number of ETM
    #    configurations. The result is checked against what the target itself recorded while running, and
    #    instruction by instruction against a reference execution of the image.
    #    The ETM that these came from has a maximum speculation depth of 1 (TRCIDR8), although it never cancels anything.
    #    Each is decoded without being told that, as has always been done, and then with.
    # Name, capture, trace overflows tolerated, cycle counts expected, speculation depth
    orbmortem_flow_tests = [
        ['etm4-flow',                       'flowtest_bb0', '0',  '0',    '0'],
        ['etm4-flow-branch-broadcast',      'flowtest_bb1', '30', '0',    '0'],
        ['etm4-flow-no-return-stack',       'flowtest_rs0', '0',  '0',    '0'],
        ['etm4-flow-cycle-count',           'flowtest_cc',  '30', '1000', '0'],
        ['etm4-flow-spec',                  'flowtest_bb0', '0',  '0',    '1'],
        ['etm4-flow-branch-broadcast-spec', 'flowtest_bb1', '30', '0',    '1'],
        ['etm4-flow-no-return-stack-spec',  'flowtest_rs0', '0',  '0',    '1'],
        ['etm4-flow-cycle-count-spec',      'flowtest_cc',  '30', '1000', '1'],
    ]

    foreach t : orbmortem_flow_tests
        test('orbmortem-' + t[0], python3,
            args: [
                orbmortem_test_dir / 'run_test.py',
                '--orbmortem', orbmortem,
                '--protocol', 'ETM4',
                '--elf', orbmortem_data_dir / 'flowtest.elf',
                '--sym', orbmortem_data_dir / 'flowtest.sym',
                '--truth', orbmortem_data_dir / 'flowtest.truth.gz',
                '--trace', orbmortem_data_dir / (t[1] + '.oflow'),
                '--calls', orbmortem_data_dir / (t[1] + '.calls'),
                '--max-overflows', t[2],
                '--min-cycle-counts', t[3],
                '--spec-depth', t[4],
            ],
            timeout: 120,
        )
    endforeach

    # 1a: The same from an ETMv3.5 trace source (a Cortex-M4). The image is the same program, built for that part.
    # Name, capture, trace overflows tolerated
    orbmortem_etm35_flow_tests = [
        ['etm35-flow',                  'flowtest_f427_bb0', '0'],
        ['etm35-flow-branch-broadcast', 'flowtest_f427_bb1', '30'],
    ]

    foreach t : orbmortem_etm35_flow_tests
        test('orbmortem-' + t[0], python3,
            args: [
                orbmortem_test_dir / 'run_test.py',
                '--orbmortem', orbmortem,
                '--protocol', 'ETM3.5',
                '--elf', orbmortem_data_dir / 'flowtest_f427.elf',
                '--sym', orbmortem_data_dir / 'flowtest_f427.sym',
                '--truth', orbmortem_data_dir / 'flowtest_f427.truth.gz',
                '--trace', orbmortem_data_dir / (t[1] + '.oflow'),
                '--calls', orbmortem_data_dir / (t[1] + '.calls'),
                '--max-overflows', t[2],
            ],
            timeout: 120,
        )
    endforeach

    # 2: Every Thumb instruction encoding; size, whether it changes the flow, and where to
    test('orbmortem-instruction-classifier', python3,
        args: [orbmortem_test_dir / 'test_disasm.py', '--disclass', disclass],
        timeout: 300,
    )

    # 3: Functions and source lines found in the image, against what the toolchain said was there
    test('orbmortem-symbols', python3,
        args: [
            orbmortem_test_dir / 'test_symbols.py',
            '--disclass', disclass,
            '--elf', orbmortem_data_dir / 'flowtest.elf',
            '--sym', orbmortem_data_dir / 'flowtest.sym',
            '--lines', orbmortem_data_dir / 'flowtest.lines.gz',
        ],
        timeout: 60,
    )

    # 3a: The same for images that are awkward; no debug information, C++, functions in more than one place, code at
    #     address zero, and an image that changes after it has been read
    test('orbmortem-loader', python3,
        args: [
            orbmortem_test_dir / 'test_loader.py',
            '--disclass', disclass,
            '--data', orbmortem_data_dir / 'loader',
        ],
        timeout: 60,
    )

    # 4: orbtop, start to finish; streams of samples in, and everything that it writes compared with what is expected
    test('orbtop-output', python3,
        args: [
            meson.current_source_dir() / 'Tests' / 'orbtop' / 'test_orbtop.py',
            '--orbtop', orbtop,
            '--images', orbmortem_data_dir,
            '--data', meson.current_source_dir() / 'Tests' / 'orbtop' / 'data',
        ],
        timeout: 300,
    )

    # 5: orbstat, the same way; a stream of calls and returns in, and the graph and the profile that it writes checked
    test('orbstat-output', python3,
        args: [
            meson.current_source_dir() / 'Tests' / 'orbstat' / 'test_orbstat.py',
            '--orbstat', orbstat,
            '--images', orbmortem_data_dir,
            '--addresses', meson.current_source_dir() / 'Tests' / 'orbtop' / 'data',
            '--data', meson.current_source_dir() / 'Tests' / 'orbstat' / 'data',
        ],
        timeout: 120,
    )

    # 6: The symbol module underneath orbtop, orbstat and orbprofile, one instruction at a time
    symlook = executable('symlook',
        sources: ['Tests/symbols/symlook.c', 'Src/symbols.c', 'Src/loadelf.c'],
        include_directories: incdirs,
        dependencies: dependencies + elf_deps,
        link_with: liborb,
        install: false,
    )

    test('symbols-lookup', python3,
        args: [
            meson.current_source_dir() / 'Tests' / 'symbols' / 'test_symbols.py',
            '--symlook', symlook,
            '--images', orbmortem_data_dir,
            '--addresses', meson.current_source_dir() / 'Tests' / 'orbtop' / 'data',
            '--data', meson.current_source_dir() / 'Tests' / 'symbols' / 'data',
        ],
        timeout: 120,
    )

    #    How much of that is done is set by -Dorbmortem_tests; see Tests/orbmortem/README.md.
    orbmortem_synth_args = {
        'quick': ['--quick'],
        'full': [],
        'sample': ['--quick', '--every', '25', '--timeout', '1200'],
    }[get_option('orbmortem_tests')]
    orbmortem_synth_timeout = get_option('orbmortem_tests') == 'quick' ? 600 : 7200

    # 4: Traces synthesised from the reference execution, to cover what the available hardware cannot be made to
    #    produce on demand; every packet format, trace starting, wrapping and being lost at every kind of place,
    #    exceptions arriving at every kind of place, and damaged data. (Leave --quick off for the full sweep.)
    test('orbmortem-synthetic-traces', python3,
        args: [
            orbmortem_test_dir / 'test_synth.py',
            '--orbmortem', orbmortem,
            '--elf', orbmortem_data_dir / 'flowtest.elf',
            '--truth', orbmortem_data_dir / 'flowtest.truth.gz',
        ] + orbmortem_synth_args,
        timeout: orbmortem_synth_timeout,
    )

    #    ...and the same for a trace source that reports WFI and WFE as branches (TRCIDR2.WFXMODE)
    test('orbmortem-synthetic-traces-wfx', python3,
        args: [
            orbmortem_test_dir / 'test_synth.py',
            '--orbmortem', orbmortem,
            '--elf', orbmortem_data_dir / 'flowtest.elf',
            '--truth', orbmortem_data_dir / 'flowtest.truth.gz',
            '--wfx-branch', '--suite', 'configs,starts,exceptions',
        ] + orbmortem_synth_args,
        timeout: orbmortem_synth_timeout,
    )

    #    ...and for an ETMv3 trace source
    test('orbmortem-synthetic-traces-etm35', python3,
        args: [
            orbmortem_test_dir / 'test_synth3.py',
            '--orbmortem', orbmortem,
            '--elf', orbmortem_data_dir / 'flowtest_f427.elf',
            '--truth', orbmortem_data_dir / 'flowtest_f427.truth.gz',
        ] + orbmortem_synth_args,
        timeout: orbmortem_synth_timeout,
    )

    # 4a: An independent check of all of that by the Arm reference decoder (OpenCSD), if a recent enough one is to be had.
    #     It is not used by anything here, only to check that orbmortem and the traces it is tested with are right.
    #     Older versions get the exception returns of M profile wrong, and that makes them no use for this.
    #     -Dreference_decoder_dir names where one has been installed, if that is not where the compiler looks;
    #     Tests/orbmortem/ci.sh fetches and builds one and passes it here. Nothing is downloaded by this build.
    opencsd_dep = dependency('', required: false)

    if not get_option('reference_decoder').disabled()
        opencsd_dir = get_option('reference_decoder_dir')
        opencsd_libdirs = opencsd_dir != '' ? [opencsd_dir / 'lib'] : []
        opencsd_args = opencsd_dir != '' ? ['-I' + opencsd_dir / 'include'] : []
        opencsd = cc.find_library('opencsd_c_api', dirs: opencsd_libdirs, static: opencsd_dir != '', required: false)
        opencsd_core = cc.find_library('opencsd', dirs: opencsd_libdirs, static: opencsd_dir != '', required: false)

        if opencsd.found() and opencsd_core.found() and cc.compiles('''
                #include <opencsd/c_api/opencsd_c_api.h>
                #if OCSD_VER_NUM < 0x010900
                #error Too old
                #endif
                int main( void ) { return 0; }''', args: opencsd_args, name: 'OpenCSD is 1.9.0 or later')
            opencsd_dep = declare_dependency(compile_args: opencsd_args, dependencies: [opencsd, opencsd_core,
                cc.find_library('stdc++', required: false), cc.find_library('m', required: false)])
        elif get_option('reference_decoder').enabled()
            error('-Dreference_decoder=enabled, and there is no OpenCSD 1.9.0 or later. ' +
                  'Install one and name it with -Dreference_decoder_dir, or use Tests/orbmortem/ci.sh, which fetches it')
        endif
    endif

    if opencsd_dep.found()
        ocsdflow = executable('ocsdflow',
            sources: ['Tests/orbmortem/tools/ocsdflow.c'],
            include_directories: incdirs,
            dependencies: [opencsd_dep],
        )

        foreach t : orbmortem_flow_tests
            if t[4] != '0'
                test('orbmortem-reference-' + t[0], python3,
                    args: [
                        orbmortem_test_dir / 'test_reference.py',
                        '--orbmortem', orbmortem,
                        '--reference', ocsdflow,
                        '--elf', orbmortem_data_dir / 'flowtest.elf',
                        '--trace', orbmortem_data_dir / (t[1] + '.oflow'),
                        '--spec-depth', t[4],
                    ],
                    timeout: 120,
                )
            endif
        endforeach

        foreach t : orbmortem_etm35_flow_tests
            test('orbmortem-reference-' + t[0], python3,
                args: [
                    orbmortem_test_dir / 'test_reference.py',
                    '--orbmortem', orbmortem,
                    '--reference', ocsdflow,
                    '--protocol', 'ETM3.5',
                    '--elf', orbmortem_data_dir / 'flowtest_f427.elf',
                    '--trace', orbmortem_data_dir / (t[1] + '.oflow'),
                ],
                timeout: 120,
            )
        endforeach

        test('orbmortem-reference-synthetic-traces-etm35', python3,
            args: [
                orbmortem_test_dir / 'test_synth3.py',
                '--orbmortem', ocsdflow,
                '--reference',
                '--elf', orbmortem_data_dir / 'flowtest_f427.elf',
                '--truth', orbmortem_data_dir / 'flowtest_f427.truth.gz',
            ] + orbmortem_synth_args,
            timeout: orbmortem_synth_timeout,
        )

        test('orbmortem-reference-synthetic-traces', python3,
            args: [
                orbmortem_test_dir / 'test_synth.py',
                '--orbmortem', ocsdflow,
                '--reference',
                '--elf', orbmortem_data_dir / 'flowtest.elf',
                '--truth', orbmortem_data_dir / 'flowtest.truth.gz',
                '--suite', 'spec',
            ] + orbmortem_synth_args,
            timeout: orbmortem_synth_timeout,
        )
    endif

    # 5: The interactive front end, driven through a pseudo terminal
    test('orbmortem-interactive', python3,
        args: [
            orbmortem_test_dir / 'test_ui.py',
            '--orbmortem', orbmortem,
            '--elf', orbmortem_data_dir / 'flowtest.elf',
            '--trace', orbmortem_data_dir / 'flowtest_bb0.oflow',
        ],
        timeout: 300,
    )

    # 6: On real hardware, for each target that we have been told is there (-Dorbmortem_hardware=f730). One at a time,
    #    there is only one probe. Run on their own with 'meson test --suite hardware'.
    foreach t : get_option('orbmortem_hardware')
        test('orbmortem-hardware-' + t, find_program(orbmortem_test_dir / 'hwtest.sh'),
            args: ['-k', '-t', t, '-o', meson.current_build_dir() / 'hwtest-' + t],
            env: ['BUILD=' + meson.current_build_dir()],
            depends: [orbmortem],
            suite: 'hardware',
            is_parallel: false,
            timeout: 900,
        )
    endforeach

    # 7: The checkers themselves
    test('orbmortem-report-checker', python3, args: [orbmortem_test_dir / 'test_checker.py'])
endif
