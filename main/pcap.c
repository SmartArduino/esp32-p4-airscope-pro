/* Field layouts: https://www.radiotap.org/fields/defined */
#include "pcap.h"

#include <string.h>

#define MAGIC_MICROSECONDS 0xa1b2c3d4
#define LINKTYPE_RADIOTAP  127

/* Radiotap fields, by bit number. They follow the header in this order. */
#define HAS_TSFT    (1u << 0)
#define HAS_FLAGS   (1u << 1)
#define HAS_RATE    (1u << 2)
#define HAS_CHANNEL (1u << 3)
#define HAS_SIGNAL  (1u << 5)
#define HAS_MCS     (1u << 19)
#define HAS_VHT     (1u << 21)
#define HAS_HE      (1u << 23)

#define FLAG_FCS         0x10
#define CHANNEL_CCK      0x0020
#define CHANNEL_OFDM     0x0040
#define CHANNEL_2GHZ     0x0080
#define CHANNEL_5GHZ     0x0100
#define CHANNEL_CCK_OFDM 0x0400

static uint8_t *put16(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    return p + 2;
}

static uint8_t *put32(uint8_t *p, uint32_t v)
{
    return put16(put16(p, v), v >> 16);
}

void pcap_file_header(uint8_t *out)
{
    out = put32(out, MAGIC_MICROSECONDS);
    out = put16(out, 2); /* version 2.4 */
    out = put16(out, 4);
    out = put32(out, 0);
    out = put32(out, 0);
    out = put32(out, PCAP_MAX_FRAME + PCAP_RECORD_HEADER);
    put32(out, LINKTYPE_RADIOTAP);
}

static bool is_cck(uint16_t rate_100kbps)
{
    return rate_100kbps == 10 || rate_100kbps == 20 || rate_100kbps == 55 || rate_100kbps == 110;
}

static uint8_t *put_ht(uint8_t *p, const aic8800_frame_t *f)
{
    *p++ = 0x01 | 0x02 | 0x04 | 0x10 | 0x20; /* known: bandwidth, MCS, guard interval, coding, STBC */
    *p++ = (f->bw_mhz == 40) | (f->gi_ns == 400) << 2 | f->ldpc << 4 | f->stbc << 5;
    *p++ = f->mcs + 8 * (f->nss - 1);
    return p;
}

static uint8_t *put_vht(uint8_t *p, const aic8800_frame_t *f)
{
    p = put16(p, 0x0001 | 0x0004 | 0x0040); /* known: STBC, guard interval, bandwidth */
    *p++ = f->stbc | (f->gi_ns == 400) << 2;
    *p++ = f->bw_mhz == 80 ? 4 : f->bw_mhz == 40 ? 1 : 0;
    *p++ = f->mcs << 4 | f->nss;
    memset(p, 0, 7); /* no other users, and no group and association IDs */
    p[3] = f->ldpc;
    return p + 7;
}

static uint8_t *put_he(uint8_t *p, const aic8800_frame_t *f)
{
    /* In the multi-user formats a frame fills only a part of the channel, which the chip does not report */
    bool whole_channel = f->he_format < 2;
    uint32_t gi = f->gi_ns == 3200 ? 2 : f->gi_ns == 1600 ? 1 : 0;

    p = put16(p, f->he_format | 0x0020 | 0x0080 | 0x0200 | (whole_channel ? 0x4000 : 0)); /* MCS, coding, STBC, bandwidth */
    p = put16(p, 0x0002);                                                                 /* guard interval */
    p = put16(p, f->mcs << 8 | f->ldpc << 13 | f->stbc << 15);
    p = put16(p, 0);
    p = put16(p, (whole_channel ? (f->bw_mhz == 80 ? 2 : f->bw_mhz == 40 ? 1 : 0) : 0) | gi << 4);
    return put16(p, f->nss << f->stbc);
}

size_t pcap_record_header(uint8_t *out, const aic8800_frame_t *f, uint64_t time_us, bool has_fcs)
{
    uint8_t *radiotap = out + 16;
    uint8_t *p = radiotap + 8;
    uint32_t present = HAS_TSFT | HAS_FLAGS | HAS_CHANNEL | HAS_SIGNAL;
    uint16_t channel = f->freq < 3000 ? CHANNEL_2GHZ : CHANNEL_5GHZ;
    uint8_t rate = 0;

    if (f->phy == AIC8800_PHY_LEGACY) {
        channel |= is_cck(f->rate_100kbps) ? CHANNEL_CCK : CHANNEL_OFDM;
        rate = f->rate_100kbps / 5; /* in units of 500 kbit/s */
        present |= rate ? HAS_RATE : 0;
    } else {
        channel |= f->freq < 3000 ? CHANNEL_CCK_OFDM : CHANNEL_OFDM;
    }

    p = put32(p, f->tsf_us);
    p = put32(p, f->tsf_us >> 32);
    *p++ = has_fcs ? FLAG_FCS : 0;
    *p++ = rate; /* padding if the field is not present */
    p = put16(p, f->freq);
    p = put16(p, channel);
    *p++ = f->rssi;
    if (f->phy == AIC8800_PHY_HT) {
        present |= HAS_MCS;
        p = put_ht(p, f);
    } else if (f->phy == AIC8800_PHY_VHT) {
        present |= HAS_VHT;
        *p++ = 0; /* alignment */
        p = put_vht(p, f);
    } else if (f->phy == AIC8800_PHY_HE) {
        present |= HAS_HE;
        *p++ = 0;
        p = put_he(p, f);
    }

    size_t radiotap_len = p - radiotap;
    put16(radiotap, 0); /* version */
    put16(radiotap + 2, radiotap_len);
    put32(radiotap + 4, present);

    uint32_t stored = f->len < PCAP_MAX_FRAME ? f->len : PCAP_MAX_FRAME;
    out = put32(out, time_us / 1000000);
    out = put32(out, time_us % 1000000);
    out = put32(out, radiotap_len + stored);
    put32(out, radiotap_len + f->len);
    return 16 + radiotap_len;
}
