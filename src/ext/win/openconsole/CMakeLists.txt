# keepterm-conhost: the headless console host of the OpenConsole PTY backend,
# built from the vendored OpenConsole (third_party/openconsole, microsoft/terminal v1.25.3521.0,
# MIT) with WIL, GSL and fmt from source. Windows only. The libraries follow the upstream MSBuild
# projects one to one (the lists were generated from them). One local patch, in
# third_party/openconsole/patches/: the client report of client_report.cpp.
#
# Its own directory, so that keepterm's API-baseline definitions (_WIN32_WINNT, NTDDI_VERSION of
# 14393, WIN32_LEAN_AND_MEAN, NOMINMAX) do not reach this code: it is built against the full SDK and
# checked at run time (a console host that fails to start falls back), like upstream.

set_property(DIRECTORY PROPERTY COMPILE_DEFINITIONS "")
set(KT_OC "${PROJECT_SOURCE_DIR}/third_party/openconsole")
set(KT_TP "${PROJECT_SOURCE_DIR}/third_party")
set(KT_OC_GEN "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY ${KT_OC_GEN})

# Generated sources: the feature flags (force-included everywhere, as upstream), the MIDL headers of
# the handoff interfaces, the atlas renderer's shaders.
add_custom_command(OUTPUT ${KT_OC_GEN}/TilFeatureStaging.h
    COMMAND powershell -NoLogo -NoProfile -NonInteractive -ExecutionPolicy ByPass
            -File ${KT_OC}/tools/Generate-FeatureStagingHeader.ps1 ${KT_OC}/src/features.xml
            -Branding Release -OutputPath ${KT_OC_GEN}/TilFeatureStaging.h
    DEPENDS ${KT_OC}/src/features.xml ${KT_OC}/tools/Generate-FeatureStagingHeader.ps1)
set(kt_oc_generated ${KT_OC_GEN}/TilFeatureStaging.h)
foreach(idl IConsoleHandoff ITerminalHandoff)
    add_custom_command(OUTPUT ${KT_OC_GEN}/${idl}.h ${KT_OC_GEN}/${idl}_i.c
        COMMAND midl /nologo /env x64 /h ${KT_OC_GEN}/${idl}.h /iid ${KT_OC_GEN}/${idl}_i.c
                /proxy ${KT_OC_GEN}/${idl}_p.c /dlldata ${KT_OC_GEN}/${idl}_dlldata.c
                /I ${KT_OC}/src/host/proxy ${KT_OC}/src/host/proxy/${idl}.idl
        DEPENDS ${KT_OC}/src/host/proxy/${idl}.idl)
    list(APPEND kt_oc_generated ${KT_OC_GEN}/${idl}.h ${KT_OC_GEN}/${idl}_i.c)
endforeach()
foreach(sh shader_ps:ps_4_0 shader_vs:vs_4_0 custom_shader_ps:ps_4_0 custom_shader_vs:vs_4_0)
    string(REPLACE ":" ";" parts ${sh})
    list(GET parts 0 name)
    list(GET parts 1 prof)
    add_custom_command(OUTPUT ${KT_OC_GEN}/${name}.h
        COMMAND fxc /nologo /T ${prof} /E main /Vn ${name} /O3 /Qstrip_debug /Qstrip_reflect
                /Fh ${KT_OC_GEN}/${name}.h ${KT_OC}/src/renderer/atlas/${name}.hlsl
        DEPENDS ${KT_OC}/src/renderer/atlas/${name}.hlsl)
    list(APPEND kt_oc_generated ${KT_OC_GEN}/${name}.h)
endforeach()
add_custom_target(kt_oc_gen DEPENDS ${kt_oc_generated})

add_compile_options(/FI${KT_OC_GEN}/TilFeatureStaging.h /Zc:inline /Zc:throwingNew /bigobj /W3)
add_compile_definitions(_WINDOWS EXTERNAL_BUILD UNICODE _UNICODE WIN32 $<$<NOT:$<CONFIG:Debug>>:NDEBUG>
    _SILENCE_STDEXT_ARR_ITERS_DEPRECATION_WARNING FMT_HEADER_ONLY)
include_directories(${KT_OC}/src/inc ${KT_OC}/dep ${KT_OC}/dep/Console ${KT_OC}/dep/Win32K
    ${KT_OC}/oss/chromium ${KT_OC}/oss/interval_tree ${KT_OC}/oss/stb
    ${KT_TP}/wil/include ${KT_TP}/gsl/include ${KT_TP}/fmt/include ${KT_OC}/src ${KT_OC_GEN})

add_executable(keepterm-conhost WIN32
    ${KT_OC}/src/host/exe/CConsoleHandoff.cpp
    ${KT_OC}/src/host/exe/exemain.cpp
)
target_include_directories(keepterm-conhost PRIVATE ${KT_OC}/src/host)
add_dependencies(keepterm-conhost kt_oc_gen)
target_link_libraries(keepterm-conhost PRIVATE kt_oc_buffer_out kt_oc_interactivity_base kt_oc_interactivity_win32 kt_oc_internal kt_oc_propslib kt_oc_renderer_base kt_oc_renderer_atlas kt_oc_renderer_gdi kt_oc_server kt_oc_terminal_adapter kt_oc_terminal_parser kt_oc_tsf kt_oc_types kt_oc_host kt_oc_audio_midi)
target_link_libraries(keepterm-conhost PRIVATE imm32.lib winmm.lib)
target_sources(keepterm-conhost PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/icu_stub.cpp ${CMAKE_CURRENT_SOURCE_DIR}/client_report.cpp)
target_link_libraries(keepterm-conhost PRIVATE bcrypt d3d11 dxgi d2d1 d3dcompiler dwrite shcore ntdll pathcch shlwapi propsys runtimeobject uiautomationcore version synchronization)

add_library(kt_oc_buffer_out STATIC
    ${KT_OC}/src/buffer/out/cursor.cpp
    ${KT_OC}/src/buffer/out/ImageSlice.cpp
    ${KT_OC}/src/buffer/out/OutputCell.cpp
    ${KT_OC}/src/buffer/out/OutputCellIterator.cpp
    ${KT_OC}/src/buffer/out/OutputCellRect.cpp
    ${KT_OC}/src/buffer/out/OutputCellView.cpp
    ${KT_OC}/src/buffer/out/Row.cpp
    ${KT_OC}/src/buffer/out/search.cpp
    ${KT_OC}/src/buffer/out/TextColor.cpp
    ${KT_OC}/src/buffer/out/TextAttribute.cpp
    ${KT_OC}/src/buffer/out/textBuffer.cpp
    ${KT_OC}/src/buffer/out/textBufferCellIterator.cpp
    ${KT_OC}/src/buffer/out/textBufferTextIterator.cpp
    ${KT_OC}/src/buffer/out/UTextAdapter.cpp
)
add_dependencies(kt_oc_buffer_out kt_oc_gen)

add_library(kt_oc_interactivity_base STATIC
    ${KT_OC}/src/interactivity/base/ApiDetector.cpp
    ${KT_OC}/src/interactivity/base/EventSynthesis.cpp
    ${KT_OC}/src/interactivity/base/HostSignalInputThread.cpp
    ${KT_OC}/src/interactivity/base/InteractivityFactory.cpp
    ${KT_OC}/src/interactivity/base/PseudoConsoleWindowAccessibilityProvider.cpp
    ${KT_OC}/src/interactivity/base/RemoteConsoleControl.cpp
    ${KT_OC}/src/interactivity/base/ServiceLocator.cpp
    ${KT_OC}/src/interactivity/base/VtApiRedirection.cpp
)
add_dependencies(kt_oc_interactivity_base kt_oc_gen)

add_library(kt_oc_interactivity_win32 STATIC
    ${KT_OC}/src/interactivity/win32/Clipboard.cpp
    ${KT_OC}/src/interactivity/win32/ConsoleControl.cpp
    ${KT_OC}/src/interactivity/win32/ConsoleInputThread.cpp
    ${KT_OC}/src/interactivity/win32/ConsoleKeyInfo.cpp
    ${KT_OC}/src/interactivity/win32/Find.cpp
    ${KT_OC}/src/interactivity/win32/Icon.cpp
    ${KT_OC}/src/interactivity/win32/Menu.cpp
    ${KT_OC}/src/interactivity/win32/screenInfoUiaProvider.cpp
    ${KT_OC}/src/interactivity/win32/SystemConfigurationProvider.cpp
    ${KT_OC}/src/interactivity/win32/uiaTextRange.cpp
    ${KT_OC}/src/interactivity/win32/Window.cpp
    ${KT_OC}/src/interactivity/win32/WindowDpiApi.cpp
    ${KT_OC}/src/interactivity/win32/WindowIo.cpp
    ${KT_OC}/src/interactivity/win32/WindowMetrics.cpp
    ${KT_OC}/src/interactivity/win32/WindowProc.cpp
    ${KT_OC}/src/interactivity/win32/windowUiaProvider.cpp
)
target_include_directories(kt_oc_interactivity_win32 PRIVATE ${KT_OC}/src/inc)
target_compile_definitions(kt_oc_interactivity_win32 PRIVATE _WINDLL)
add_dependencies(kt_oc_interactivity_win32 kt_oc_gen)
target_link_libraries(kt_oc_interactivity_win32 PRIVATE kt_oc_renderer_atlas)

add_library(kt_oc_renderer_atlas STATIC
    ${KT_OC}/src/renderer/atlas/AtlasEngine.cpp
    ${KT_OC}/src/renderer/atlas/AtlasEngine.api.cpp
    ${KT_OC}/src/renderer/atlas/AtlasEngine.r.cpp
    ${KT_OC}/src/renderer/atlas/Backend.cpp
    ${KT_OC}/src/renderer/atlas/BackendD2D.cpp
    ${KT_OC}/src/renderer/atlas/BackendD3D.cpp
    ${KT_OC}/src/renderer/atlas/BuiltinGlyphs.cpp
    ${KT_OC}/src/renderer/atlas/dwrite_helpers.cpp
    ${KT_OC}/src/renderer/atlas/DWriteTextAnalysis.cpp
    ${KT_OC}/src/renderer/atlas/pch.cpp
    ${KT_OC}/src/renderer/atlas/stb_rect_pack.cpp
    ${KT_OC}/src/renderer/atlas/wic.cpp
)
target_include_directories(kt_oc_renderer_atlas PRIVATE ${KT_OC}/oss/stb)
add_dependencies(kt_oc_renderer_atlas kt_oc_gen)

add_library(kt_oc_internal STATIC
    ${KT_OC}/src/internal/stubs.cpp
)
add_dependencies(kt_oc_internal kt_oc_gen)

add_library(kt_oc_propslib STATIC
    ${KT_OC}/src/propslib/DelegationConfig.cpp
    ${KT_OC}/src/propslib/RegistrySerialization.cpp
    ${KT_OC}/src/propslib/ShortcutSerialization.cpp
    ${KT_OC}/src/propslib/TrueTypeFontList.cpp
)
add_dependencies(kt_oc_propslib kt_oc_gen)

add_library(kt_oc_renderer_base STATIC
    ${KT_OC}/src/renderer/base/CSSLengthPercentage.cpp
    ${KT_OC}/src/renderer/base/FontInfo.cpp
    ${KT_OC}/src/renderer/base/FontInfoBase.cpp
    ${KT_OC}/src/renderer/base/FontInfoDesired.cpp
    ${KT_OC}/src/renderer/base/FontResource.cpp
    ${KT_OC}/src/renderer/base/RenderEngineBase.cpp
    ${KT_OC}/src/renderer/base/RenderSettings.cpp
    ${KT_OC}/src/renderer/base/renderer.cpp
)
add_dependencies(kt_oc_renderer_base kt_oc_gen)

add_library(kt_oc_renderer_gdi STATIC
    ${KT_OC}/src/renderer/gdi/invalidate.cpp
    ${KT_OC}/src/renderer/gdi/math.cpp
    ${KT_OC}/src/renderer/gdi/paint.cpp
    ${KT_OC}/src/renderer/gdi/state.cpp
)
add_dependencies(kt_oc_renderer_gdi kt_oc_gen)
target_link_libraries(kt_oc_renderer_gdi PRIVATE usp10.lib)

add_library(kt_oc_server STATIC
    ${KT_OC}/src/server/ApiDispatchers.cpp
    ${KT_OC}/src/server/ApiDispatchersInternal.cpp
    ${KT_OC}/src/server/ApiMessage.cpp
    ${KT_OC}/src/server/ApiMessageState.cpp
    ${KT_OC}/src/server/ApiSorter.cpp
    ${KT_OC}/src/server/ConDrvDeviceComm.cpp
    ${KT_OC}/src/server/ConsoleShimPolicy.cpp
    ${KT_OC}/src/server/DeviceHandle.cpp
    ${KT_OC}/src/server/Entrypoints.cpp
    ${KT_OC}/src/server/IoDispatchers.cpp
    ${KT_OC}/src/server/IoSorter.cpp
    ${KT_OC}/src/server/ObjectHandle.cpp
    ${KT_OC}/src/server/ObjectHeader.cpp
    ${KT_OC}/src/server/ProcessHandle.cpp
    ${KT_OC}/src/server/ProcessList.cpp
    ${KT_OC}/src/server/ProcessPolicy.cpp
    ${KT_OC}/src/server/WaitBlock.cpp
    ${KT_OC}/src/server/WaitQueue.cpp
    ${KT_OC}/src/server/WinNTControl.cpp
)
add_dependencies(kt_oc_server kt_oc_gen)

add_library(kt_oc_terminal_adapter STATIC
    ${KT_OC}/src/terminal/adapter/adaptDispatch.cpp
    ${KT_OC}/src/terminal/adapter/FontBuffer.cpp
    ${KT_OC}/src/terminal/adapter/InteractDispatch.cpp
    ${KT_OC}/src/terminal/adapter/MacroBuffer.cpp
    ${KT_OC}/src/terminal/adapter/PageManager.cpp
    ${KT_OC}/src/terminal/adapter/SixelParser.cpp
    ${KT_OC}/src/terminal/adapter/adaptDispatchGraphics.cpp
    ${KT_OC}/src/terminal/adapter/terminalOutput.cpp
)
add_dependencies(kt_oc_terminal_adapter kt_oc_gen)
target_link_libraries(kt_oc_terminal_adapter PRIVATE kt_oc_types kt_oc_terminal_input)

add_library(kt_oc_types STATIC
    ${KT_OC}/src/types/CodepointWidthDetector.cpp
    ${KT_OC}/src/types/ColorFix.cpp
    ${KT_OC}/src/types/convert.cpp
    ${KT_OC}/src/types/colorTable.cpp
    ${KT_OC}/src/types/GlyphWidth.cpp
    ${KT_OC}/src/types/ScreenInfoUiaProviderBase.cpp
    ${KT_OC}/src/types/sgrStack.cpp
    ${KT_OC}/src/types/ThemeUtils.cpp
    ${KT_OC}/src/types/UiaTextRangeBase.cpp
    ${KT_OC}/src/types/UiaTracing.cpp
    ${KT_OC}/src/types/TermControlUiaTextRange.cpp
    ${KT_OC}/src/types/TermControlUiaProvider.cpp
    ${KT_OC}/src/types/Viewport.cpp
    ${KT_OC}/src/types/utils.cpp
)
add_dependencies(kt_oc_types kt_oc_gen)

add_library(kt_oc_terminal_input STATIC
    ${KT_OC}/src/terminal/input/mouseInput.cpp
    ${KT_OC}/src/terminal/input/terminalInput.cpp
    ${KT_OC}/src/terminal/input/TestHook.cpp
)
add_dependencies(kt_oc_terminal_input kt_oc_gen)
target_link_libraries(kt_oc_terminal_input PRIVATE kt_oc_types)

add_library(kt_oc_terminal_parser STATIC
    ${KT_OC}/src/terminal/parser/InputStateMachineEngine.cpp
    ${KT_OC}/src/terminal/parser/OutputStateMachineEngine.cpp
    ${KT_OC}/src/terminal/parser/stateMachine.cpp
    ${KT_OC}/src/terminal/parser/tracing.cpp
    ${KT_OC}/src/terminal/parser/base64.cpp
)
add_dependencies(kt_oc_terminal_parser kt_oc_gen)

add_library(kt_oc_tsf STATIC
    ${KT_OC}/src/tsf/Handle.cpp
    ${KT_OC}/src/tsf/Implementation.cpp
)
add_dependencies(kt_oc_tsf kt_oc_gen)

add_library(kt_oc_host STATIC
    ${KT_OC}/src/host/alias.cpp
    ${KT_OC}/src/host/cmdline.cpp
    ${KT_OC}/src/host/ConsoleArguments.cpp
    ${KT_OC}/src/host/readDataCooked.cpp
    ${KT_OC}/src/host/consoleInformation.cpp
    ${KT_OC}/src/host/dbcs.cpp
    ${KT_OC}/src/host/directio.cpp
    ${KT_OC}/src/host/getset.cpp
    ${KT_OC}/src/host/globals.cpp
    ${KT_OC}/src/host/handle.cpp
    ${KT_OC}/src/host/history.cpp
    ${KT_OC}/src/host/init.cpp
    ${KT_OC}/src/host/input.cpp
    ${KT_OC}/src/host/inputBuffer.cpp
    ${KT_OC}/src/host/inputKeyInfo.cpp
    ${KT_OC}/src/host/inputReadHandleData.cpp
    ${KT_OC}/src/host/misc.cpp
    ${KT_OC}/src/host/ntprivapi.cpp
    ${KT_OC}/src/host/output.cpp
    ${KT_OC}/src/host/outputStream.cpp
    ${KT_OC}/src/host/PtySignalInputThread.cpp
    ${KT_OC}/src/host/readData.cpp
    ${KT_OC}/src/host/readDataDirect.cpp
    ${KT_OC}/src/host/readDataRaw.cpp
    ${KT_OC}/src/host/registry.cpp
    ${KT_OC}/src/host/renderData.cpp
    ${KT_OC}/src/host/renderFontDefaults.cpp
    ${KT_OC}/src/host/screenInfo.cpp
    ${KT_OC}/src/host/scrolling.cpp
    ${KT_OC}/src/host/selection.cpp
    ${KT_OC}/src/host/selectionInput.cpp
    ${KT_OC}/src/host/selectionState.cpp
    ${KT_OC}/src/host/settings.cpp
    ${KT_OC}/src/host/srvinit.cpp
    ${KT_OC}/src/host/stream.cpp
    ${KT_OC}/src/host/tracing.cpp
    ${KT_OC}/src/host/utils.cpp
    ${KT_OC}/src/host/VtInputThread.cpp
    ${KT_OC}/src/host/VtIo.cpp
    ${KT_OC}/src/host/writeData.cpp
    ${KT_OC}/src/host/_output.cpp
    ${KT_OC}/src/host/_stream.cpp
    ${KT_OC}/src/host/AccessibilityNotifier.cpp
)
add_dependencies(kt_oc_host kt_oc_gen)

add_library(kt_oc_audio_midi STATIC
    ${KT_OC}/src/audio/midi/MidiAudio.cpp
)
add_dependencies(kt_oc_audio_midi kt_oc_gen)

kt_win_resources(keepterm-conhost "keepterm console host")
# Next to keepterm.exe, where the OpenConsole backend looks for it.
set_target_properties(keepterm-conhost PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/src)
add_dependencies(keepterm keepterm-conhost)
