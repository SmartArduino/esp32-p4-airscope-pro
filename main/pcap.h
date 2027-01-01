/* Byte layout of a pcap file with radiotap headers, as Wireshark reads it. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aic8800.h"

#define PCAP_FILE_HEADER   24
#define PCAP_RECORD_HEADER (16 + 36) /* largest possible */
#define PCAP_MAX_FRAME     16384     /* longer frames are cut */

/* Writes PCAP_FILE_HEADER bytes. */
void pcap_file_header(uint8_t *out);

/* Writes everything that goes in front of the frame and returns its size. has_fcs tells whether the
 * frame ends with its checksum. */
size_t pcap_record_header(uint8_t *out, const aic8800_frame_t *f, uint64_t time_us, bool has_fcs);
