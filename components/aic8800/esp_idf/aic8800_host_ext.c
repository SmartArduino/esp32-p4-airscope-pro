// SPDX-License-Identifier: Apache-2.0
#include <string.h>

#include "aic8800_host_ext.h"

#include "aic_sock.h"
#include "cfgrwnx.h"
#include "fhost.h"
#include "fhost_api.h"
#include "fhost_cntrl.h"
#include "fhost_config.h"
#include "fhost_rx.h"
#include "rtos_port.h"
#include "rwnx_defs.h"
#include "rwnx_main.h"

void fhost_scan_start(void); // fhost.c, not in a header

#define SCAN_VIF 1 // the vendor scan uses this interface, and so does the monitor

size_t aic_ext_channels(uint16_t *freqs, size_t max)
{
    size_t n = 0;

    for (int i = 0; i < fhost_chan.chan2G4_cnt && n < max; i++) {
        freqs[n++] = fhost_chan.chan2G4[i].freq;
    }
    for (int i = 0; i < fhost_chan.chan5G_cnt && n < max; i++) {
        freqs[n++] = fhost_chan.chan5G[i].freq;
    }
    return n;
}

static struct rwnx_survey_info *survey_slot(uint16_t freq)
{
    for (int i = 0; i < fhost_chan.chan2G4_cnt; i++) {
        if (fhost_chan.chan2G4[i].freq == freq) {
            return &g_rwnx_hw->survey[i];
        }
    }
    for (int i = 0; i < fhost_chan.chan5G_cnt; i++) {
        if (fhost_chan.chan5G[i].freq == freq) {
            return &g_rwnx_hw->survey[fhost_chan.chan2G4_cnt + i];
        }
    }
    return NULL;
}

void aic_ext_survey_clear(uint16_t freq)
{
    struct rwnx_survey_info *s = survey_slot(freq);

    if (s) {
        s->filled = 0;
    }
}

int aic_ext_survey_get(uint16_t freq, aic_ext_survey_t *out)
{
    const struct rwnx_survey_info *s = survey_slot(freq);

    if (!s || !(s->filled & SURVEY_INFO_TIME) || s->freq != freq) {
        return -1;
    }
    out->time_ms = s->chan_time_ms;
    out->busy_ms = s->chan_time_busy_ms;
    out->noise_dbm = s->noise_dbm;
    return 0;
}

// Same exchange as the vendor's fhost_scan(), but with no SSID in the request. The firmware then
// scans passively: it sends no probe requests, so the measurement does not disturb the channel.
static int scan_and_wait(struct fhost_cntrl_link *link, uint16_t freq)
{
    int freqs[2] = { freq, 0 };
    struct cfgrwnx_scan cmd;
    struct cfgrwnx_resp resp;
    struct cfgrwnx_msg_hdr hdr;

    memset(&cmd, 0, sizeof(cmd));
    cmd.hdr.len = sizeof(cmd);
    cmd.hdr.id = CFGRWNX_SCAN_CMD;
    cmd.hdr.resp_queue = link->queue;
    cmd.fhost_vif_idx = SCAN_VIF;
    cmd.freqs = freqs;
    cmd.sock = link->sock_send;
    resp.hdr.len = sizeof(resp);
    resp.hdr.id = CFGRWNX_SCAN_RESP;
    if (fhost_cntrl_cfgrwnx_cmd_send(&cmd.hdr, &resp.hdr) || resp.status != CFGRWNX_SUCCESS) {
        return -1;
    }
    fhost_scan_start();

    // 0 means that nothing came for 10 s
    while (aic_recv(link->sock_recv, &hdr, sizeof(hdr), AIC_MSG_PEEK) > 0) {
        if (hdr.id == CFGRWNX_SCAN_DONE_EVENT) {
            struct cfgrwnx_scan_completed done;
            int len = aic_recv(link->sock_recv, &done, sizeof(done), 0);
            return len == sizeof(done) && done.status == CFGRWNX_SUCCESS ? 0 : -1;
        }
        struct cfgrwnx_scan_result res;
        memset(&res, 0, sizeof(res));
        aic_recv(link->sock_recv, &res, sizeof(res), 0);
        if (res.payload) {
            aicwf_rtos_free(res.payload);
        }
    }
    return -1;
}

int aic_ext_passive_scan(uint16_t freq)
{
    int ret = -1;
    struct fhost_cntrl_link *link = fhost_cntrl_cfgrwnx_link_open();

    if (!link) {
        return -1;
    }
    if (!fhost_set_vif_type(link, SCAN_VIF, VIF_UNKNOWN, false) &&
        !fhost_set_vif_type(link, SCAN_VIF, VIF_STA, false)) {
        ret = scan_and_wait(link, freq);
        fhost_set_vif_type(link, SCAN_VIF, VIF_UNKNOWN, false);
    }
    fhost_cntrl_cfgrwnx_link_close(link);
    return ret;
}

size_t aic_ext_scan_count(void)
{
    return fhost_get_scan_results_cnt();
}

int aic_ext_scan_result(size_t idx, uint8_t bssid[6], char ssid[33], uint16_t *freq, int8_t *rssi)
{
    struct mac_scan_result r;

    if (!fhost_get_scan_results(NULL, idx, 1, &r) || !r.chan) {
        return -1;
    }
    size_t n = r.ssid.length > 32 ? 32 : r.ssid.length;
    memcpy(bssid, r.bssid.array, 6);
    memcpy(ssid, r.ssid.array, n);
    ssid[n] = '\0';
    *freq = r.chan->freq;
    *rssi = r.rssi;
    return 0;
}

// The monitor callback gets a pointer to rx_buf->payload; the receive vector sits in front of it
void aic_ext_rxinfo(const uint8_t *payload, aic_ext_rxinfo_t *out)
{
    const struct fhost_rx_buf_tag *buf =
        (const struct fhost_rx_buf_tag *)(payload - offsetof(struct fhost_rx_buf_tag, payload));
    const struct hw_rxhdr *hdr = (const struct hw_rxhdr *)&buf->info.vect.frmlen;
    const struct hw_rx_vector_1 *v = &hdr->rx_vect1;

    memset(out, 0, sizeof(*out));
    out->tsf = (uint64_t)hdr->tsf_hi << 32 | hdr->tsf_lo;
    static uint8_t last_ampdu;
    out->new_ppdu = hdr->mpdu_cnt <= 1 || hdr->ampdu_cnt != last_ampdu;
    last_ampdu = hdr->ampdu_cnt;
    out->format = v->format_mod;
    out->bw = v->ch_bw;
    out->leg_rate = v->leg_rate;
    out->nss = 1;
    if (out->format == 2 || out->format == 3) {
        out->mcs = v->ht.mcs % 8;
        out->nss = v->ht.mcs / 8 + 1;
        out->gi = v->ht.short_gi;
        out->ldpc = v->ht.fec;
        out->stbc = v->ht.stbc;
    } else if (out->format == 4) {
        out->mcs = v->vht.mcs;
        out->nss = v->vht.nss + 1;
        out->gi = v->vht.short_gi;
        out->ldpc = v->vht.fec;
        out->stbc = v->vht.stbc;
    } else if (out->format >= 5) {
        out->mcs = v->he.mcs;
        out->nss = v->he.nss + 1;
        out->gi = v->he.gi_type;
        out->ldpc = v->he.fec;
        out->stbc = v->he.stbc;
    }
}
