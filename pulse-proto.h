#ifndef NLS_AUDIO_PULSE_PROTO
#define NLS_AUDIO_PULSE_PROTO
#include <stdint.h>
#define PP_MAGIC 0x3150504eU
struct pp_request { uint32_t magic, version; };
#endif
