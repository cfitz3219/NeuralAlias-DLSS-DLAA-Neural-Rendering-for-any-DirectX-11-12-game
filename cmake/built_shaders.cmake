# Programs compiled when NeuralAlias is built and used as bytes, so that nothing is compiled while a game runs
# (flow_shader_entries.hpp says what that cost). Microsoft's own fxc.exe from the Windows SDK compiles them. No program of
# ours is made and run for it: two small ones did that, and a new unsigned program that starts at once and writes files is
# what Windows Defender is suspicious of (it quarantined one on 2026-12-29).
if(NOT NA_REFEREE_FXC)
  message(FATAL_ERROR "fxc.exe (Windows SDK) was not found: it compiles NeuralAlias's shaders. Install the Windows SDK, or pass -DNA_REFEREE_FXC=<path>.")
endif()
set(NA_J2 "${CMAKE_CURRENT_SOURCE_DIR}/src/host_dx12/j2")
set(NA_SHADER_TOOLS "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

function(na_shader_text output source begin) # further arguments: files the source includes
  add_custom_command(OUTPUT "${output}"
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE=${source}" "-DBEGIN=${begin}" "-DOUTPUT=${output}" -P "${NA_SHADER_TOOLS}/raw_shader_text.cmake"
    DEPENDS "${source}" ${ARGN} "${NA_SHADER_TOOLS}/raw_shader_text.cmake"
    COMMENT "Shader text of ${source}"
    VERBATIM)
endfunction()
function(na_built_shader output array hlsl entry) # further arguments: fxc options
  set(code "${output}.cso")
  add_custom_command(OUTPUT "${output}"
    COMMAND "${NA_REFEREE_FXC}" /nologo /T cs_5_0 /E "${entry}" /O3 ${ARGN} /Fo "${code}" "${hlsl}"
    COMMAND "${CMAKE_COMMAND}" "-DINPUT=${code}" "-DNAME=${array}" "-DOUTPUT=${output}" -P "${NA_SHADER_TOOLS}/bytes_to_source.cmake"
    DEPENDS "${hlsl}" "${NA_SHADER_TOOLS}/bytes_to_source.cmake"
    BYPRODUCTS "${code}"
    COMMENT "FXC: ${array}"
    VERBATIM)
endfunction()

# The motion programs: every name in flow_shader_entries.hpp.
set(flow_dir "${CMAKE_BINARY_DIR}/generated/j2_flow")
file(MAKE_DIRECTORY "${flow_dir}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${NA_J2}/flow_shader_entries.hpp")
na_shader_text("${flow_dir}/flow_0.hlsl" "${NA_J2}/flow_shaders.hpp" "kFlowShader[] =" "${NA_J2}/pair_light_shader.inc")
na_shader_text("${flow_dir}/flow_1.hlsl" "${NA_J2}/flow_shaders.hpp" "kCandidateShader[] =")
file(READ "${NA_J2}/flow_shader_entries.hpp" entries)
string(REGEX MATCHALL "{[01], \"[a-z_0-9]+\"}" entries "${entries}")
if(NOT entries)
  message(FATAL_ERROR "flow_shader_entries.hpp names no program")
endif()
set(flow_outputs "")
set(includes "")
set(table "")
foreach(item IN LISTS entries)
  string(REGEX MATCH "{([01]), \"([a-z_0-9]+)\"}" item "${item}")
  set(source "${CMAKE_MATCH_1}")
  set(entry "${CMAKE_MATCH_2}")
  na_built_shader("${flow_dir}/${entry}.inc" "kBuilt_${entry}" "${flow_dir}/flow_${source}.hlsl" "${entry}")
  list(APPEND flow_outputs "${flow_dir}/${entry}.inc")
  string(APPEND includes "#include \"${entry}.inc\"\n")
  string(APPEND table "    {${source}, \"${entry}\", kBuilt_${entry}, sizeof kBuilt_${entry}},\n")
endforeach()
file(CONFIGURE OUTPUT "${flow_dir}/flow_programs_built.inc" @ONLY CONTENT
"// Made by cmake/built_shaders.cmake from flow_shader_entries.hpp. Not kept in the repository.
@includes@struct BuiltProgram { int source; const char* name; const unsigned char* bytes; size_t size; };
static const BuiltProgram kBuiltPrograms[] = {
@table@};
")
add_custom_target(flow_programs_built DEPENDS ${flow_outputs})

# The sharpener's variants. The packed ones hold sharpen_pipeline.cpp's numbers for strengths 74, 75 and 150.
set(sharpen_dir "${CMAKE_BINARY_DIR}/generated/j2_sharpen")
file(MAKE_DIRECTORY "${sharpen_dir}")
na_shader_text("${sharpen_dir}/sharpen.hlsl" "${NA_J2}/sharpen_edge_shader.inc" "")
set(sharpen_outputs "")
set(includes "")
function(na_sharpener name full_color detail grain step strength limit display keep_alpha)
  na_built_shader("${sharpen_dir}/${name}.inc" "k${name}" "${sharpen_dir}/sharpen.hlsl" main
    /D "SHARP_FULL_COLOR=${full_color}" /D "SHARP_DETAIL=${detail}" /D "SHARP_GRAIN=${grain}" /D "SHARP_STEP=${step}"
    /D "SHARP_LIMIT=${limit}" /D "SHARP_STRENGTH=${strength}" /D "SHARP_DISPLAY=${display}" /D "SHARP_KEEP_ALPHA=${keep_alpha}")
  set(sharpen_outputs ${sharpen_outputs} "${sharpen_dir}/${name}.inc" PARENT_SCOPE)
  set(includes "${includes}#include \"${name}.inc\"\n" PARENT_SCOPE)
endfunction()
na_sharpener(Options 0 detailGain grainGain edgeStep colorStrength maxOutput 0 0)
na_sharpener(Full 1 detailGain grainGain edgeStep colorStrength maxOutput 0 0)
na_sharpener(Packed49 1 1.36 1.36 0.153733333 "(74.0/150.0)" 64512.0 0 0)
na_sharpener(Packed50 1 1.447368421 1.371052632 0.155 .5 64512.0 0 0)
na_sharpener(Packed100 1 8.0 2.2 0.25 1.0 64512.0 0 0)
na_sharpener(Display 0 detailGain grainGain edgeStep colorStrength maxOutput 1 0)
# Written over the game's picture, whose alpha stays: for an upscaler that overwrites the alpha (FSR 3.1).
na_sharpener(OptionsKeepAlpha 0 detailGain grainGain edgeStep colorStrength maxOutput 0 1)
na_sharpener(FullKeepAlpha 1 detailGain grainGain edgeStep colorStrength maxOutput 0 1)
file(CONFIGURE OUTPUT "${sharpen_dir}/sharpen_programs_built.inc" @ONLY CONTENT
"// Made by cmake/built_shaders.cmake. Not kept in the repository.
@includes@")
add_custom_target(sharpen_programs_built DEPENDS ${sharpen_outputs})

# The interface paste: one program per picture encoding (na::color::ShaderMode) and kind.
set(paste_dir "${CMAKE_BINARY_DIR}/generated/hud_paste")
file(MAKE_DIRECTORY "${paste_dir}")
na_shader_text("${paste_dir}/see_through.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/src/core/see_through.hpp" "kSeeThroughHlsl[] =")
na_shader_text("${paste_dir}/hud_paste.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/src/host_dx12/fg/hud_paste_shader.inc" "" "${paste_dir}/see_through.hlsl")
set(paste_outputs "")
set(includes "")
foreach(encoding 0 1 2)
  foreach(kind Plain SeeThrough Coverage Scaled)
    set(name "Paste${encoding}${kind}")
    set(coverage 0)
    set(scaled 0)
    set(see_through 0)
    if(kind STREQUAL "Coverage")
      set(coverage 1)
    elseif(kind STREQUAL "Scaled")
      set(scaled 1)
    elseif(kind STREQUAL "SeeThrough")
      set(see_through 1)
    endif()
    na_built_shader("${paste_dir}/${name}.inc" "k${name}" "${paste_dir}/hud_paste.hlsl" main
      /D "NA_PICTURE=${encoding}" /D "MEASURE_COVERAGE=${coverage}" /D "SCALED=${scaled}" /D "SEE_THROUGH=${see_through}")
    list(APPEND paste_outputs "${paste_dir}/${name}.inc")
    string(APPEND includes "#include \"${name}.inc\"\n")
  endforeach()
endforeach()
file(CONFIGURE OUTPUT "${paste_dir}/hud_paste_programs_built.inc" @ONLY CONTENT
"// Made by cmake/built_shaders.cmake. Not kept in the repository.
@includes@")
add_custom_target(hud_paste_programs_built DEPENDS ${paste_outputs})
