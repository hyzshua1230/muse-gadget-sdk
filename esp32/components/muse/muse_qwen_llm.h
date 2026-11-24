#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start domestic Qwen LLM streaming chat completion for user prompt.
 * Only invoked in S8 Live mode.
 */
bool muse_qwen_llm_start(const char *user_text, uint32_t generation);

/**
 * Drains newly streamed token chunk into out_buf.
 * Returns:
 *   > 0: number of bytes read (null-terminated in out_buf)
 *     0: no new token available yet (still waiting)
 *    -1: error occurred (inspect muse_qwen_llm_error())
 * *done is set to true when the SSE stream is completely finished.
 */
int muse_qwen_llm_read(uint32_t generation, char *out_buf, size_t out_buf_size, bool *done);

/**
 * Cancel any ongoing LLM generation immediately.
 */
void muse_qwen_llm_cancel(void);

/**
 * Clear multi-turn dialogue history context.
 */
void muse_qwen_llm_clear_history(void);

/**
 * Return error category string.
 */
const char *muse_qwen_llm_error(void);

#ifdef __cplusplus
}
#endif
