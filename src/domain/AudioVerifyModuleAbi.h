#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MZT_AUDIO_VERIFY_ABI_VERSION 1u
#define MZT_AUDIO_VERIFY_MODULE_FILENAME "libmuzaiten-audio-verify.so"
#define MZT_AUDIO_VERIFY_ENV_VAR "MUZAITEN_AUDIO_VERIFY_MODULE"
#define MZT_AUDIO_VERIFY_ABI_VERSION_SYMBOL "mzt_audio_verify_abi_version"
#define MZT_AUDIO_VERIFY_PROBE_SYMBOL "mzt_audio_verify_probe_fd"

#if defined(__GNUC__) || defined(__clang__)
#define MZT_AUDIO_VERIFY_EXPORT __attribute__((visibility("default")))
#else
#define MZT_AUDIO_VERIFY_EXPORT
#endif

typedef enum MztAudioVerifyResult {
    MZT_AUDIO_DECODABLE = 0,
    MZT_AUDIO_UNDECODABLE = 1,
    MZT_AUDIO_INCONCLUSIVE = 2
} MztAudioVerifyResult;

typedef struct MztAudioVerifyRequest {
    uint32_t abi_version;
    int fd;
    const char *filename_hint;
    uint64_t max_bytes_read;
    int max_audio_packets;
} MztAudioVerifyRequest;

typedef uint32_t (*MztAudioVerifyAbiVersionFn)(void);
typedef MztAudioVerifyResult (*MztAudioVerifyProbeFdFn)(
    const MztAudioVerifyRequest *request,
    char *error_buf,
    size_t error_buf_size);

MZT_AUDIO_VERIFY_EXPORT uint32_t mzt_audio_verify_abi_version(void);
MZT_AUDIO_VERIFY_EXPORT MztAudioVerifyResult mzt_audio_verify_probe_fd(
    const MztAudioVerifyRequest *request,
    char *error_buf,
    size_t error_buf_size);

#ifdef __cplusplus
}
#endif
