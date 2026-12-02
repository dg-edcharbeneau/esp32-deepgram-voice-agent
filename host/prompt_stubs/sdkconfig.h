/*
 * Host stub for sdkconfig.h. agent_prompt.c still includes it, but the prompt
 * has no build-gated blocks: the speech-stack choice and the one-line prompt
 * override were removed, and the duplex block is now chosen per session from
 * agent_prompt_ctx_t.full_duplex, which prompt_dump.c sets (--half for the
 * other variant). So there is nothing to define. Kept as the include target,
 * and as the place any future gate's host default would go.
 */
#pragma once
