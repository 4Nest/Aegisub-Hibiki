hibiki_test_args = []
if host_machine.system() == 'windows'
    hibiki_test_args += ['/utf-8', '-D_CRT_SECURE_NO_WARNINGS']
endif

hibiki_tests_exe = executable(
    'hibiki-tests',
    files('test_m0_foundation.cpp'),
    libresrc_headers,
    include_directories: [hibiki_inc, hibiki_tp_inc, libaegisub_inc, libresrc_inc],
    cpp_args: hibiki_test_args,
    link_with: [aegisub_hibiki, hibiki_pffft, libaegisub, libresrc],
    dependencies: [gtest_dep, gmock_dep, hibiki_sys_deps, hibiki_ffmpeg_deps, deps],
)

test('hibiki foundation', hibiki_tests_exe)
