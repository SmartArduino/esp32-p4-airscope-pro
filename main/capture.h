/* Records the frames of one channel to pcap files on the TF card. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CAPTURE_IDLE, /* the other fields describe the last recording, if there was one */
    CAPTURE_STARTING,
    CAPTURE_RUNNING,
    CAPTURE_STOPPING,
} capture_phase_t;

typedef enum {
    CAPTURE_OK,
    CAPTURE_NO_CARD,
    CAPTURE_CARD_UNREADABLE,
    CAPTURE_CARD_FULL,
    CAPTURE_WRITE_FAILED,
    CAPTURE_RADIO_FAILED,
    CAPTURE_NO_MEMORY,
} capture_result_t;

typedef struct {
    capture_phase_t phase;
    capture_result_t result; /* why the recording ended; CAPTURE_OK if it was stopped by the user */
    char file[48];           /* relative to the card, empty if there is no file */
    uint32_t files;          /* a long recording is split */
    uint32_t seconds;
    uint32_t frames;
    uint32_t management;
    uint32_t control;
    uint32_t data;
    uint32_t lost;           /* frames that did not fit into memory because the card was too slow */
    uint64_t bytes;
    uint32_t free_mb;        /* left on the card */
} capture_state_t;

/* on_change is called from the capture task, about twice per second while recording. */
void capture_init(void (*on_change)(void));

/* Both return at once; the phase tells when it is done. The channel measurement pauses meanwhile. */
void capture_start(uint16_t freq, uint8_t channel, bool management_only);
void capture_stop(void);

void capture_snapshot(capture_state_t *out);
