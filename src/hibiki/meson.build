hibiki_inc = include_directories('include')

hibiki_tp_inc = include_directories(
    'third_party',
    'third_party/signalsmith-stretch/include',
    'third_party/signalsmith-linear/include',
    'third_party/pffft',
    is_system: true,
)

# Compile pffft as an isolated C static library with relaxed warnings.
hibiki_pffft_c_args = ['-D_USE_MATH_DEFINES']
if host_machine.system() == 'windows'
    hibiki_pffft_c_args += ['/wd4244', '/wd4267', '/wd4305']
else
    hibiki_pffft_c_args += ['-Wno-unused-function', '-Wno-sign-compare']
endif

hibiki_pffft = static_library(
    'hibiki_pffft',
    files('third_party/pffft/pffft.c'),
    include_directories: include_directories('third_party/pffft'),
    c_args: hibiki_pffft_c_args,
    override_options: ['warning_level=1'],
)

hibiki_sys_deps = [dep_gl]
if host_machine.system() == 'windows'
    hibiki_sys_deps += [
        cc.find_library('ws2_32', required: true),
        cc.find_library('d3d11', required: true),
        cc.find_library('dxgi', required: true),
        cc.find_library('avrt', required: true),
        cc.find_library('gdi32', required: true),
        cc.find_library('ole32', required: true),
        cc.find_library('windowscodecs', required: true),
    ]
endif

hibiki_ffmpeg_deps = []
hibiki_has_ffmpeg_hw = false
if dep_avail.contains('FFMS2')
    avfmt_dep = dependency('libavformat', required: false)
    avcod_dep = dependency('libavcodec', required: false)
    sws_dep = dependency('libswscale', required: false)
    avutl_dep = dependency('libavutil', required: false)
    if avfmt_dep.found() and avcod_dep.found() and sws_dep.found() and avutl_dep.found()
        hibiki_ffmpeg_deps = [avfmt_dep, avcod_dep, sws_dep, avutl_dep]
        hibiki_has_ffmpeg_hw = true
    endif
endif

hibiki_defines = []
if get_option('hibiki_profile_isolation')
    hibiki_defines += '-DWITH_HIBIKI_PROFILE_ISOLATION=1'
else
    hibiki_defines += '-DWITH_HIBIKI_PROFILE_ISOLATION=0'
endif

if host_machine.system() == 'windows'
    hibiki_defines += [
        '-DWITH_HIBIKI_FFMPEG_D3D11VA=1',
        '-DWITH_HIBIKI_FFMPEG_DXVA2=1',
    ]
    if get_option('hibiki_ffmpeg_nvdec')
        hibiki_defines += '-DWITH_HIBIKI_FFMPEG_NVDEC=1'
    else
        hibiki_defines += '-DWITH_HIBIKI_FFMPEG_NVDEC=0'
    endif
else
    hibiki_defines += [
        '-DWITH_HIBIKI_FFMPEG_D3D11VA=0',
        '-DWITH_HIBIKI_FFMPEG_DXVA2=0',
        '-DWITH_HIBIKI_FFMPEG_NVDEC=0',
    ]
endif

hibiki_core_src = files(
    'audio/audio_dsp.cpp',
    'audio/priority_audio_cache.cpp',
    'audio/simd_fft.cpp',
    'core/context_ext.cpp',
    'core/profile_isolation.cpp',
    'core/runtime_caps.cpp',
    'service/host_bridge_manager.cpp',
    'service/service_gateway.cpp',
    'timing/scene_detector.cpp',
    'timing/smart_timing.cpp',
    'video/frame_padding.cpp',
    'video/gif_exporter.cpp',
    'video/hdr_tonemap.cpp',
    'video/logical_canvas.cpp',
    'video/video_out_modern_gl.cpp',
    'visual/ass_transform_solver.cpp',
    'visual/mocha_tracker.cpp',
    'visual/png_overlay_pgs.cpp',
    'visual/text_outline_extractor.cpp',
    'visual/warp_mesh.cpp',
)

hibiki_cpp_args = hibiki_defines
if hibiki_has_ffmpeg_hw
    hibiki_cpp_args += '-DWITH_HIBIKI_FFMPEG_HW=1'
endif
if host_machine.system() == 'windows'
    hibiki_cpp_args += ['/utf-8']
endif

aegisub_hibiki = static_library(
    'aegisub_hibiki',
    hibiki_core_src,
    include_directories: [hibiki_inc, hibiki_tp_inc, libaegisub_inc],
    cpp_args: hibiki_cpp_args,
    cpp_pch: ['include/hibiki_pre.h'],
    link_with: [hibiki_pffft],
    dependencies: [hibiki_sys_deps, hibiki_ffmpeg_deps, boost_dep],
)

# Thin wxWidgets/Command bridge files compiled into the main executable target.
hibiki_ui_src = files(
    'core/commands.cpp',
    'service/bridge_workbench.cpp',
    'service/mcp_runtime.cpp',
    'timing/timing_commands.cpp',
    'video/gif_export_command.cpp',
    'video/padding_commands.cpp',
    'video/video_color_picker.cpp',
    'visual/dialog_font_picker.cpp',
    'visual/visual_commands.cpp',
    'visual/visual_tool_free_transform.cpp',
)

if host_machine.system() == 'windows'
    hibiki_ui_src += files(
        'audio/audio_player_wasapi.cpp',
        'audio/audio_player_xaudio2.cpp',
    )
endif

hibiki_compile_args = []
if hibiki_has_ffmpeg_hw
    hibiki_ui_src += files('video/video_provider_ffmpeg_hw.cpp')
    hibiki_compile_args += '-DWITH_HIBIKI_FFMPEG_HW=1'
endif

hibiki_dep = declare_dependency(
    link_with: [aegisub_hibiki, hibiki_pffft],
    include_directories: [hibiki_inc, hibiki_tp_inc],
    compile_args: hibiki_compile_args,
    dependencies: hibiki_sys_deps + hibiki_ffmpeg_deps,
)
