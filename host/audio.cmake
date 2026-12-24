# Only the published OpenSL ES ABI is needed. Gitiles archives embed the
# download time, so verify its stable base64 file responses individually.
function(stain_sl_header name hash)
    set(revision 5674f27e4c8333495518d07a676d0664d92fd74d)
    set(root "https://android.googlesource.com/platform/frameworks/wilhelm/+")
    set(path "${CMAKE_CURRENT_BINARY_DIR}/opensles/SLES/${name}")
    file(DOWNLOAD "${root}/${revision}/include/SLES/${name}?format=TEXT"
        "${path}.b64" EXPECTED_HASH SHA256=${hash} TLS_VERIFY ON)
    execute_process(COMMAND base64 --decode "${path}.b64"
        OUTPUT_FILE "${path}.tmp" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${path}.tmp" "${path}"
        COMMAND_ERROR_IS_FATAL ANY)
    file(REMOVE "${path}.tmp")
endfunction()

stain_sl_header(OpenSLES.h 29c5a16db970258a96148cab81c92c656c0b3d05d446e681e1f94ca3b67bb287)
stain_sl_header(OpenSLES_Android.h 58a56ccf0c2c861687b27bb18aa2a1e158417dd60931ee24a72435447e045ca8)
stain_sl_header(OpenSLES_AndroidConfiguration.h 884c746634b68103c981d26cb475bd0675f8b248e4ebb60e7c63e95791f05820)
stain_sl_header(OpenSLES_AndroidMetadata.h 4e82e55c31ba9e72219fe0ee8c612bed164dfd928a907f6f9c3e960877c167e6)
stain_sl_header(OpenSLES_Platform.h 0be8d34fe52e384f9e237db94c1934adb801ea06882a4df8e0e7429e0ad831d6)

add_library(stain_audio_headers INTERFACE)
target_include_directories(stain_audio_headers SYSTEM INTERFACE "${CMAKE_CURRENT_BINARY_DIR}/opensles")
