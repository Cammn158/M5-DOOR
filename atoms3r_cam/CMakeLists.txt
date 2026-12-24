# Standalone AtomS3R-Cam (ESP32-S3-PICO-1-N8R8 + GC0308) Face Recognition Firmware
# Target: ESP-IDF v5.3+ (esp32s3)
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(atoms3r_cam)

# ESP-IDF 5.4.0 (PlatformIO espressif32@6.10.0) lacks MALLOC_CAP_SIMD required by esp-dl >=3.3.
# On ESP32-S3 all DRAM/PSRAM heaps support PIE SIMD and esp-dl already requests 16-byte alignment.
file(READ "$ENV{IDF_PATH}/components/heap/include/esp_heap_caps.h" _ESP_HEAP_CAPS_HDR)
string(FIND "${_ESP_HEAP_CAPS_HDR}" "MALLOC_CAP_SIMD" _HAS_SIMD_CAP)
if(_HAS_SIMD_CAP EQUAL -1)
    idf_build_set_property(COMPILE_OPTIONS "-DMALLOC_CAP_SIMD=0" APPEND)
endif()

# PlatformIO's SCons ESP-IDF builder does not execute esp-dl's custom target_add_aligned_binary_data
# commands, so pre-pack the .espdl models and generate their .espdl.S files at configure time.
function(_atoms3r_prepack_espdl name model_files)
    set(_espdl_dir "${CMAKE_SOURCE_DIR}/managed_components/espressif__esp-dl")
    set(_pack_py "${_espdl_dir}/fbs_loader/pack_espdl_models.py")
    set(_embed_cmake "${_espdl_dir}/fbs_loader/cmake/data_file_embed_asm_aligned.cmake")
    set(_packed "${CMAKE_BINARY_DIR}/espdl_models/${name}.espdl")
    set(_asm_out "${CMAKE_BINARY_DIR}/${name}.espdl.S")
    if(EXISTS "${_asm_out}" OR NOT EXISTS "${_pack_py}" OR NOT EXISTS "${_embed_cmake}")
        return()
    endif()
    idf_build_get_property(_py PYTHON)
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/espdl_models")
    execute_process(
        COMMAND "${_py}" "${_pack_py}" --model_path ${model_files} --out_file "${_packed}"
        RESULT_VARIABLE _rv1)
    if(NOT _rv1 EQUAL 0)
        message(FATAL_ERROR "Failed to pack ${name}.espdl (${_rv1})")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            -D "DATA_FILE=${_packed}"
            -D "SOURCE_FILE=${_asm_out}"
            -D "FILE_TYPE=BINARY"
            -P "${_embed_cmake}"
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        RESULT_VARIABLE _rv2)
    if(NOT _rv2 EQUAL 0)
        message(FATAL_ERROR "Failed to generate ${_asm_out} (${_rv2})")
    endif()
endfunction()

function(_atoms3r_prepack_all_models)
    set(_det_dir "${CMAKE_SOURCE_DIR}/managed_components/espressif__human_face_detect/models/s3")
    set(_feat_dir "${CMAKE_SOURCE_DIR}/managed_components/espressif__human_face_recognition/models/s3")
    if(CONFIG_HUMAN_FACE_DETECT_MODEL_IN_FLASH_RODATA)
        set(_det_models)
        if(CONFIG_FLASH_HUMAN_FACE_DETECT_MSRMNP_S8_V1)
            list(APPEND _det_models "${_det_dir}/human_face_detect_msr_s8_v1.espdl"
                                    "${_det_dir}/human_face_detect_mnp_s8_v1.espdl")
        endif()
        if(CONFIG_FLASH_ESPDET_PICO_224_224_FACE)
            list(APPEND _det_models "${_det_dir}/espdet_pico_224_224_face.espdl")
        endif()
        if(CONFIG_FLASH_ESPDET_PICO_416_416_FACE)
            list(APPEND _det_models "${_det_dir}/espdet_pico_416_416_face.espdl")
        endif()
        if(_det_models)
            _atoms3r_prepack_espdl("human_face_detect" "${_det_models}")
        endif()
    endif()
    if(CONFIG_HUMAN_FACE_FEAT_MODEL_IN_FLASH_RODATA)
        set(_feat_models)
        if(CONFIG_FLASH_HUMAN_FACE_FEAT_MFN_S8_V1)
            list(APPEND _feat_models "${_feat_dir}/human_face_feat_mfn_s8_v1.espdl")
        endif()
        if(CONFIG_FLASH_HUMAN_FACE_FEAT_MBF_S8_V1)
            list(APPEND _feat_models "${_feat_dir}/human_face_feat_mbf_s8_v1.espdl")
        endif()
        if(_feat_models)
            _atoms3r_prepack_espdl("human_face_feat" "${_feat_models}")
        endif()
    endif()
endfunction()

cmake_language(DEFER CALL _atoms3r_prepack_all_models)
