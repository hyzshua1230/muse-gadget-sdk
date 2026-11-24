#pragma once
#include <cstdint>
#include <cstddef>

#ifdef __cplusplus
extern "C" {
#endif

// Pre-warms or opens WebSocket connection to DashScope realtime TTS service
bool muse_qwen_tts_stream_begin(uint32_t generation);

// Sends text segment to be synthesized on the realtime WebSocket stream
bool muse_qwen_tts_stream_start(const char *text, uint32_t generation);

// Checks if synthesis is complete or has PCM frames
// Returns:
//   1: Success, *pcm and *frames populated with 24000Hz mono PCM16
//   0: Still in progress
//  -1: Failed
int muse_qwen_tts_stream_result(uint32_t generation, int16_t **pcm, size_t *frames);

// Cancels any in-flight synthesis and cleanly closes WebSocket connection
void muse_qwen_tts_stream_cancel(void);

// Returns error category ("service", "network", "timeout", etc.)
const char *muse_qwen_tts_stream_error(void);

#ifdef __cplusplus
}
#endif
