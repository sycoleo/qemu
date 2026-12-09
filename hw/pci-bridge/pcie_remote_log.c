/*
 * PCIe Remote Bridge Packet Logger Implementation
 *
 * Thread-safe packet logger supporting:
 *   - QEMU native trace-events (-trace pcie_remote_*)
 *   - Optional per-endpoint log file / stderr / stdout output
 *   - Compact text format ("text", default) and JSON Lines ("json" / "jsonl")
 *   - Full decoding of Phase 1 frames (HELLO, CFG_READ, CFG_WRITE, CPL)
 *     plus generic hex logging for future/reserved frames (MEM, MSI, RESET)
 *   - Link state transitions (LINK_UP / LINK_DOWN) and local drop reasons
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/thread.h"
#include "hw/pci/pci.h"
#include "hw/pci-bridge/pcie_remote_log.h"
#include "trace/trace-hw_pci_bridge.h"

#define PCIE_REMOTE_LOG_MAX_HEX_BYTES 64U

struct PcieRemoteLogger {
    char *label;
    char *path;
    PcieRemoteLogFormat format;
    FILE *fp;
    bool owns_fp;
    QemuMutex lock;
};

static const char *log_dir_str(PcieRemoteLogDir dir)
{
    return (dir == PCIE_REMOTE_LOG_TX) ? "TX" : "RX";
}

static const char *cfg_type_str(uint8_t cfg_type)
{
    switch (cfg_type) {
    case PCIE_REMOTE_CFG_TYPE0:
        return "T0";
    case PCIE_REMOTE_CFG_TYPE1:
        return "T1";
    default:
        return "T?";
    }
}

static const char *cpl_status_str(uint8_t status)
{
    switch (status) {
    case PCIE_REMOTE_CPL_SC:
        return "SC";
    case PCIE_REMOTE_CPL_UR:
        return "UR";
    case PCIE_REMOTE_CPL_CRS:
        return "CRS";
    case PCIE_REMOTE_CPL_CA:
        return "CA";
    default:
        return "UNK";
    }
}

static const char *msg_type_str(uint16_t type)
{
    switch (type) {
    case PCIE_REMOTE_MSG_HELLO:
        return "HELLO";
    case PCIE_REMOTE_MSG_CFG_READ:
        return "CFG_RD";
    case PCIE_REMOTE_MSG_CFG_WRITE:
        return "CFG_WR";
    case PCIE_REMOTE_MSG_CPL:
        return "CPL";
    case PCIE_REMOTE_MSG_RESET:
        return "RESET";
    case PCIE_REMOTE_MSG_MEM_READ:
        return "MEM_RD";
    case PCIE_REMOTE_MSG_MEM_WRITE:
        return "MEM_WR";
    case PCIE_REMOTE_MSG_MSI:
        return "MSI";
    default:
        return "UNKNOWN";
    }
}

static void json_append_escaped(GString *out, const char *str)
{
    const unsigned char *p;

    g_string_append_c(out, '"');
    if (str) {
        for (p = (const unsigned char *)str; *p; p++) {
            switch (*p) {
            case '"':
                g_string_append(out, "\\\"");
                break;
            case '\\':
                g_string_append(out, "\\\\");
                break;
            case '\n':
                g_string_append(out, "\\n");
                break;
            case '\r':
                g_string_append(out, "\\r");
                break;
            case '\t':
                g_string_append(out, "\\t");
                break;
            default:
                if (*p < 0x20) {
                    g_string_append_printf(out, "\\u%04x", *p);
                } else {
                    g_string_append_c(out, (char)*p);
                }
                break;
            }
        }
    }
    g_string_append_c(out, '"');
}

static void log_write_line(PcieRemoteLogger *log, const char *line)
{
    if (!log || !log->fp) {
        return;
    }

    qemu_mutex_lock(&log->lock);
    fputs(line, log->fp);
    fputc('\n', log->fp);
    fflush(log->fp);
    qemu_mutex_unlock(&log->lock);
}

static void log_append_ts_text(GString *s, int64_t ts_us, const char *label)
{
    g_string_append_printf(s, "[%" PRId64 ".%06" PRId64 "] [%s] ",
                           ts_us / G_USEC_PER_SEC,
                           ts_us % G_USEC_PER_SEC,
                           label);
}

static void log_append_hex(GString *s, const void *buf, uint32_t len)
{
    const uint8_t *bytes = buf;
    uint32_t limit = MIN(len, PCIE_REMOTE_LOG_MAX_HEX_BYTES);
    uint32_t i;

    for (i = 0; i < limit; i++) {
        g_string_append_printf(s, "%02x", bytes[i]);
    }
    if (len > limit) {
        g_string_append(s, "...");
    }
}

PcieRemoteLogger *pcie_remote_log_create(const char *label,
                                         const char *path,
                                         const char *format_str,
                                         Error **errp)
{
    PcieRemoteLogFormat fmt = PCIE_REMOTE_LOG_FMT_TEXT;
    PcieRemoteLogger *log;
    FILE *fp = NULL;
    bool owns_fp = false;

    if (format_str && format_str[0]) {
        if (g_ascii_strcasecmp(format_str, "text") == 0) {
            fmt = PCIE_REMOTE_LOG_FMT_TEXT;
        } else if (g_ascii_strcasecmp(format_str, "json") == 0 ||
                   g_ascii_strcasecmp(format_str, "jsonl") == 0) {
            fmt = PCIE_REMOTE_LOG_FMT_JSON;
        } else {
            error_setg(errp,
                       "pcie-remote-log: unknown log-format '%s' "
                       "(expected 'text' or 'json')", format_str);
            return NULL;
        }
    }

    if (path && path[0]) {
        if (strcmp(path, "stderr") == 0) {
            fp = stderr;
        } else if (strcmp(path, "stdout") == 0) {
            fp = stdout;
        } else {
            fp = fopen(path, "a");
            if (!fp) {
                error_setg_errno(errp, errno,
                                 "pcie-remote-log: failed to open '%s'", path);
                return NULL;
            }
            setvbuf(fp, NULL, _IOLBF, 0);
            owns_fp = true;
        }
    }

    log = g_new0(PcieRemoteLogger, 1);
    log->label = g_strdup((label && label[0]) ? label : "pcie-remote");
    log->path = g_strdup(path);
    log->format = fmt;
    log->fp = fp;
    log->owns_fp = owns_fp;
    qemu_mutex_init(&log->lock);

    return log;
}

void pcie_remote_log_destroy(PcieRemoteLogger *log)
{
    if (!log) {
        return;
    }

    if (log->fp) {
        fflush(log->fp);
        if (log->owns_fp) {
            fclose(log->fp);
        }
        log->fp = NULL;
    }

    qemu_mutex_destroy(&log->lock);
    g_free(log->label);
    g_free(log->path);
    g_free(log);
}

void pcie_remote_log_frame(PcieRemoteLogger *log,
                           PcieRemoteLogDir dir,
                           const PcieRemoteMsgHdr *hdr,
                           const void *payload,
                           int64_t rtt_us,
                           const char *detail)
{
    uint16_t type;
    uint32_t seq;
    uint32_t len;
    const char *dir_s;
    const char *label;
    int64_t ts_us;
    g_autoptr(GString) line = NULL;

    if (!log || !hdr) {
        return;
    }

    type = le16_to_cpu(hdr->type);
    seq = le32_to_cpu(hdr->seq_id);
    len = le32_to_cpu(hdr->payload_len);
    dir_s = log_dir_str(dir);
    label = log->label;

    if (type == PCIE_REMOTE_MSG_HELLO &&
        payload && len == sizeof(PcieRemoteHello)) {
        PcieRemoteHello hello;
        uint32_t features;
        uint32_t max_payload;

        memcpy(&hello, payload, sizeof(hello));
        features = le32_to_cpu(hello.features);
        max_payload = le32_to_cpu(hello.max_payload);

        trace_pcie_remote_hello(label, dir_s, seq, features, max_payload);
        if (!log->fp) {
            return;
        }

        ts_us = g_get_real_time();
        line = g_string_sized_new(128);
        if (log->format == PCIE_REMOTE_LOG_FMT_TEXT) {
            log_append_ts_text(line, ts_us, label);
            g_string_append_printf(line,
                                   "%s seq=%u HELLO features=0x%x "
                                   "max_payload=%u",
                                   dir_s, seq, features, max_payload);
        } else {
            g_string_append_printf(line, "{\"ts_us\":%" PRId64 ",\"label\":",
                                   ts_us);
            json_append_escaped(line, label);
            g_string_append_printf(line,
                                   ",\"dir\":\"%s\",\"seq\":%u,"
                                   "\"type\":\"HELLO\",\"features\":%u,"
                                   "\"max_payload\":%u}",
                                   dir_s, seq, features, max_payload);
        }
        log_write_line(log, line->str);
        return;
    }

    if ((type == PCIE_REMOTE_MSG_CFG_READ ||
         type == PCIE_REMOTE_MSG_CFG_WRITE) &&
        payload && len == sizeof(PcieRemoteCfgReq)) {
        PcieRemoteCfgReq req;
        const char *op = msg_type_str(type);
        const char *ct;
        uint8_t dev;
        uint8_t fn;
        uint16_t off;
        uint16_t lim;
        uint32_t data;
        char bdf[16];

        memcpy(&req, payload, sizeof(req));
        ct = cfg_type_str(req.cfg_type);
        dev = PCI_SLOT(req.devfn);
        fn = PCI_FUNC(req.devfn);
        off = le16_to_cpu(req.offset);
        lim = le16_to_cpu(req.limit);
        data = le32_to_cpu(req.data);
        snprintf(bdf, sizeof(bdf), "%02x:%02x.%u", req.bus, dev, fn);

        trace_pcie_remote_cfg_req(label, dir_s, seq, op, ct, bdf,
                                  off, req.size, data);
        if (!log->fp) {
            return;
        }

        ts_us = g_get_real_time();
        line = g_string_sized_new(192);
        if (log->format == PCIE_REMOTE_LOG_FMT_TEXT) {
            log_append_ts_text(line, ts_us, label);
            g_string_append_printf(line,
                                   "%s seq=%u %s type=%s bdf=%02x:%02x.%u "
                                   "off=0x%03x size=%u lim=%u",
                                   dir_s, seq, op, ct, req.bus, dev, fn,
                                   off, req.size, lim);
            if (type == PCIE_REMOTE_MSG_CFG_WRITE) {
                g_string_append_printf(line, " data=0x%08x", data);
            }
            if (detail && detail[0]) {
                g_string_append_printf(line, " detail=%s", detail);
            }
        } else {
            g_string_append_printf(line, "{\"ts_us\":%" PRId64 ",\"label\":",
                                   ts_us);
            json_append_escaped(line, label);
            g_string_append_printf(line,
                                   ",\"dir\":\"%s\",\"seq\":%u,\"type\":\"%s\","
                                   "\"cfg_type\":\"%s\",\"bus\":%u,\"dev\":%u,"
                                   "\"fn\":%u,\"bdf\":\"%02x:%02x.%u\","
                                   "\"offset\":%u,\"size\":%u,\"limit\":%u",
                                   dir_s, seq, op, ct, req.bus, dev, fn,
                                   req.bus, dev, fn, off, req.size, lim);
            if (type == PCIE_REMOTE_MSG_CFG_WRITE) {
                g_string_append_printf(line,
                                       ",\"data\":%u,\"data_hex\":\"0x%08x\"",
                                       data, data);
            }
            if (detail && detail[0]) {
                g_string_append(line, ",\"detail\":");
                json_append_escaped(line, detail);
            }
            g_string_append_c(line, '}');
        }
        log_write_line(log, line->str);
        return;
    }

    if (type == PCIE_REMOTE_MSG_CPL &&
        payload && len == sizeof(PcieRemoteCpl)) {
        PcieRemoteCpl cpl;
        const char *st;
        uint32_t data;

        memcpy(&cpl, payload, sizeof(cpl));
        st = cpl_status_str(cpl.status);
        data = le32_to_cpu(cpl.data);

        trace_pcie_remote_cpl(label, dir_s, seq, st, data, rtt_us,
                              detail ? detail : "");
        if (!log->fp) {
            return;
        }

        ts_us = g_get_real_time();
        line = g_string_sized_new(160);
        if (log->format == PCIE_REMOTE_LOG_FMT_TEXT) {
            log_append_ts_text(line, ts_us, label);
            g_string_append_printf(line,
                                   "%s seq=%u CPL status=%s data=0x%08x",
                                   dir_s, seq, st, data);
            if (rtt_us >= 0) {
                g_string_append_printf(line, " rtt=%" PRId64 "us", rtt_us);
            }
            if (detail && detail[0]) {
                g_string_append_printf(line, " detail=%s", detail);
            }
        } else {
            g_string_append_printf(line, "{\"ts_us\":%" PRId64 ",\"label\":",
                                   ts_us);
            json_append_escaped(line, label);
            g_string_append_printf(line,
                                   ",\"dir\":\"%s\",\"seq\":%u,"
                                   "\"type\":\"CPL\",\"status\":\"%s\","
                                   "\"data\":%u,\"data_hex\":\"0x%08x\"",
                                   dir_s, seq, st, data, data);
            if (rtt_us >= 0) {
                g_string_append_printf(line, ",\"rtt_us\":%" PRId64, rtt_us);
            }
            if (detail && detail[0]) {
                g_string_append(line, ",\"detail\":");
                json_append_escaped(line, detail);
            }
            g_string_append_c(line, '}');
        }
        log_write_line(log, line->str);
        return;
    }

    if (type == PCIE_REMOTE_MSG_RESET &&
        payload && len == sizeof(PcieRemoteResetReq)) {
        PcieRemoteResetReq rreq;
        const char *rt;

        memcpy(&rreq, payload, sizeof(rreq));
        switch (rreq.reset_type) {
        case PCIE_REMOTE_RESET_HOT:
            rt = "HOT";
            break;
        case PCIE_REMOTE_RESET_FUNDAMENTAL:
            rt = "FUNDAMENTAL";
            break;
        default:
            rt = "UNKNOWN";
            break;
        }

        trace_pcie_remote_reset(label, dir_s, seq, rt, detail ? detail : "");
        if (!log->fp) {
            return;
        }

        ts_us = g_get_real_time();
        line = g_string_sized_new(144);
        if (log->format == PCIE_REMOTE_LOG_FMT_TEXT) {
            log_append_ts_text(line, ts_us, label);
            g_string_append_printf(line, "%s seq=%u RESET type=%s",
                                   dir_s, seq, rt);
            if (detail && detail[0]) {
                g_string_append_printf(line, " detail=%s", detail);
            }
        } else {
            g_string_append_printf(line, "{\"ts_us\":%" PRId64 ",\"label\":",
                                   ts_us);
            json_append_escaped(line, label);
            g_string_append_printf(line,
                                   ",\"dir\":\"%s\",\"seq\":%u,"
                                   "\"type\":\"RESET\",\"reset_type\":\"%s\"",
                                   dir_s, seq, rt);
            if (detail && detail[0]) {
                g_string_append(line, ",\"detail\":");
                json_append_escaped(line, detail);
            }
            g_string_append_c(line, '}');
        }
        log_write_line(log, line->str);
        return;
    }

    /* Generic fallback for future (MEM/MSI/RESET) or malformed frames */
    trace_pcie_remote_msg_raw(label, dir_s, seq, msg_type_str(type), type, len);
    if (!log->fp) {
        return;
    }

    ts_us = g_get_real_time();
    line = g_string_sized_new(160);
    if (log->format == PCIE_REMOTE_LOG_FMT_TEXT) {
        log_append_ts_text(line, ts_us, label);
        g_string_append_printf(line, "%s seq=%u %s(type=%u) len=%u",
                               dir_s, seq, msg_type_str(type), type, len);
        if (payload && len > 0) {
            g_string_append(line, " payload=0x");
            log_append_hex(line, payload, len);
        }
        if (rtt_us >= 0) {
            g_string_append_printf(line, " rtt=%" PRId64 "us", rtt_us);
        }
        if (detail && detail[0]) {
            g_string_append_printf(line, " detail=%s", detail);
        }
    } else {
        g_string_append_printf(line, "{\"ts_us\":%" PRId64 ",\"label\":",
                               ts_us);
        json_append_escaped(line, label);
        g_string_append_printf(line,
                               ",\"dir\":\"%s\",\"seq\":%u,\"type\":\"%s\","
                               "\"raw_type\":%u,\"payload_len\":%u",
                               dir_s, seq, msg_type_str(type), type, len);
        if (payload && len > 0) {
            g_string_append(line, ",\"payload_hex\":\"");
            log_append_hex(line, payload, len);
            g_string_append_c(line, '"');
        }
        if (rtt_us >= 0) {
            g_string_append_printf(line, ",\"rtt_us\":%" PRId64, rtt_us);
        }
        if (detail && detail[0]) {
            g_string_append(line, ",\"detail\":");
            json_append_escaped(line, detail);
        }
        g_string_append_c(line, '}');
    }
    log_write_line(log, line->str);
}

void pcie_remote_log_drop(PcieRemoteLogger *log,
                          const char *op,
                          uint8_t cfg_type,
                          uint8_t bus,
                          uint8_t devfn,
                          uint16_t offset,
                          uint8_t size,
                          const char *reason,
                          int64_t rtt_us)
{
    const char *ct = cfg_type_str(cfg_type);
    const char *op_s = (op && op[0]) ? op : "CFG";
    const char *rsn = (reason && reason[0]) ? reason : "unknown";
    uint8_t dev = PCI_SLOT(devfn);
    uint8_t fn = PCI_FUNC(devfn);
    char bdf[16];
    int64_t ts_us;
    g_autoptr(GString) line = NULL;

    if (!log) {
        return;
    }

    snprintf(bdf, sizeof(bdf), "%02x:%02x.%u", bus, dev, fn);
    trace_pcie_remote_drop(log->label, op_s, ct, bdf, offset, size,
                           rsn, rtt_us);
    if (!log->fp) {
        return;
    }

    ts_us = g_get_real_time();
    line = g_string_sized_new(192);
    if (log->format == PCIE_REMOTE_LOG_FMT_TEXT) {
        log_append_ts_text(line, ts_us, log->label);
        g_string_append_printf(line,
                               "DROP %s type=%s bdf=%02x:%02x.%u "
                               "off=0x%03x size=%u reason=%s",
                               op_s, ct, bus, dev, fn, offset, size, rsn);
        if (rtt_us >= 0) {
            g_string_append_printf(line, " rtt=%" PRId64 "us", rtt_us);
        }
    } else {
        g_string_append_printf(line, "{\"ts_us\":%" PRId64 ",\"label\":",
                               ts_us);
        json_append_escaped(line, log->label);
        g_string_append_printf(line,
                               ",\"dir\":\"DROP\",\"type\":\"%s\","
                               "\"cfg_type\":\"%s\",\"bus\":%u,\"dev\":%u,"
                               "\"fn\":%u,\"bdf\":\"%02x:%02x.%u\","
                               "\"offset\":%u,\"size\":%u,\"reason\":",
                               op_s, ct, bus, dev, fn, bus, dev, fn,
                               offset, size);
        json_append_escaped(line, rsn);
        if (rtt_us >= 0) {
            g_string_append_printf(line, ",\"rtt_us\":%" PRId64, rtt_us);
        }
        g_string_append_c(line, '}');
    }
    log_write_line(log, line->str);
}

void pcie_remote_log_link(PcieRemoteLogger *log,
                          bool link_up,
                          const char *transport_path)
{
    const char *state = link_up ? "UP" : "DOWN";
    const char *path = (transport_path && transport_path[0]) ? transport_path
                                                             : "";
    int64_t ts_us;
    g_autoptr(GString) line = NULL;

    if (!log) {
        return;
    }

    trace_pcie_remote_link(log->label, state, path);
    if (!log->fp) {
        return;
    }

    ts_us = g_get_real_time();
    line = g_string_sized_new(128);
    if (log->format == PCIE_REMOTE_LOG_FMT_TEXT) {
        log_append_ts_text(line, ts_us, log->label);
        g_string_append_printf(line, "LINK_%s path=%s", state, path);
    } else {
        g_string_append_printf(line, "{\"ts_us\":%" PRId64 ",\"label\":",
                               ts_us);
        json_append_escaped(line, log->label);
        g_string_append_printf(line, ",\"event\":\"LINK_%s\",\"path\":", state);
        json_append_escaped(line, path);
        g_string_append_c(line, '}');
    }
    log_write_line(log, line->str);
}
