#include "Terminal.h"
#include "HostInternal.h"
#include <charconv>
#include <system_error>

namespace tv::host_detail {
namespace {

const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const std::string& in) {
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < in.size()) {
        const unsigned v = (static_cast<unsigned char>(in[i]) << 16) |
                           (static_cast<unsigned char>(in[i + 1]) << 8) |
                           static_cast<unsigned char>(in[i + 2]);
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back(kB64[v & 63]);
        i += 3;
    }
    if (i < in.size()) {
        unsigned v = static_cast<unsigned char>(in[i]) << 16;
        if (i + 1 < in.size()) v |= static_cast<unsigned char>(in[i + 1]) << 8;
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(i + 1 < in.size() ? kB64[(v >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

int b64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool base64Decode(const std::string& in, std::string& out) {
    out.clear();
    if (in.size() > 96 * 1024) return false;
    unsigned acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\r' || c == '\n') continue;
        const int v = b64Value(c);
        if (v < 0) return false;
        acc = (acc << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xFF));
        }
    }
    return out.size() <= 64 * 1024;
}

} // namespace

void registerTerminalRoutes(http::Server& srv) {
    srv.Post("/api/terminal/create", [](const Req& r, Res& res) {
        int cols = 80, rows = 24;
        if (!r.body.empty()) {
            auto doc = parseBody(r.body);
            if (doc && doc.isObject()) {
                cols = doc.root().i32("cols", 80);
                rows = doc.root().i32("rows", 24);
            }
        }
        std::string id, err;
        int status = 500;
        if (!terminal::createSession(cols, rows, id, &err, &status)) {
            return replyError(res, err.empty() ? "Could not start terminal." : err, status);
        }
        auto out = MutJsonDoc::object();
        out.root().set("id", id);
        reply(res, out);
    });

    srv.Get("/api/terminal/output", [](const Req& r, Res& res) {
        const std::string id = r.get_param_value("id");
        uint64_t after = 0;
        const std::string afterStr = r.get_param_value("after");
        if (!afterStr.empty()) {
            unsigned long long parsed = 0;
            const char* begin = afterStr.data();
            const char* end = begin + afterStr.size();
            const auto [ptr, ec] = std::from_chars(begin, end, parsed);
            if (ec != std::errc{} || ptr != end) return replyError(res, "Invalid output offset.", 400);
            after = static_cast<uint64_t>(parsed);
        }
        terminal::OutputChunk chunk;
        std::string err;
        int status = 500;
        if (!terminal::readOutput(id, after, chunk, &err, &status)) {
            return replyError(res, err.empty() ? "Terminal session not found." : err, status);
        }
        auto out = MutJsonDoc::object();
        out.root().set("data", base64Encode(chunk.data))
                  .set("next", chunk.next)
                  .set("exited", chunk.exited)
                  .set("dropped", chunk.dropped);
        if (chunk.exited) out.root().set("exitCode", chunk.exitCode);
        reply(res, out);
    });

    srv.Post("/api/terminal/input", [](const Req& r, Res& res) {
        auto doc = parseBody(r.body);
        if (!doc || !doc.isObject()) return replyError(res, "Invalid JSON body", 400);
        const std::string id = doc.root().str("id");
        std::string data;
        if (!base64Decode(doc.root().str("data"), data)) return replyError(res, "Invalid terminal input", 400);
        std::string err;
        int status = 500;
        if (!terminal::writeInput(id, data, &err, &status)) {
            return replyError(res, err.empty() ? "Could not write terminal input." : err, status);
        }
        replyEmpty(res);
    });

    srv.Post("/api/terminal/resize", [](const Req& r, Res& res) {
        auto doc = parseBody(r.body);
        if (!doc || !doc.isObject()) return replyError(res, "Invalid JSON body", 400);
        std::string err;
        int status = 500;
        if (!terminal::resizeSession(doc.root().str("id"), doc.root().i32("cols", 0), doc.root().i32("rows", 0), &err, &status)) {
            return replyError(res, err.empty() ? "Could not resize terminal." : err, status);
        }
        replyEmpty(res);
    });

    srv.Post("/api/terminal/close", [](const Req& r, Res& res) {
        auto doc = parseBody(r.body);
        if (doc && doc.isObject()) terminal::closeSession(doc.root().str("id"));
        replyEmpty(res);
    });
}

} // namespace tv::host_detail
