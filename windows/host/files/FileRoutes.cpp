#include "FileBrowser.h"
#include "HostInternal.h"

namespace tv::host_detail {
namespace {

void replyFilesError(Res& res, const std::string& err, int status) {
    replyError(res, err.empty() ? "Could not complete the request." : err, status);
}

} // namespace

void registerFileRoutes(http::Server& srv) {
    srv.Get("/api/files/roots", [](const Req&, Res& res) {
        std::string err;
        auto roots = files::listRoots(&err);
        auto doc = MutJsonDoc::object();
        auto arr = doc.root().addArr("drives");
        for (const auto& d : roots.drives) {
            auto row = arr.pushObj();
            row.set("name", d.name).set("label", d.label).set("path", d.path).set("kind", d.kind);
        }
        if (!roots.home.empty()) doc.root().set("home", roots.home);
        if (!err.empty()) doc.root().set("warning", err);
        reply(res, doc);
    });

    srv.Get("/api/files/list", [](const Req& r, Res& res) {
        files::Listing listing;
        std::string err;
        int status = 500;
        if (!files::listDirectory(r.get_param_value("path"), listing, &err, &status)) {
            return replyFilesError(res, err, status);
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("path", listing.path);
        if (!listing.parent.empty()) doc.root().set("parent", listing.parent);
        doc.root().set("truncated", listing.truncated);
        auto arr = doc.root().addArr("entries");
        for (const auto& e : listing.entries) {
            auto row = arr.pushObj();
            row.set("name", e.name)
               .set("path", e.path)
               .set("dir", e.dir)
               .set("hidden", e.hidden)
               .set("link", e.link)
               .set("size", e.size)
               .set("mtime", e.mtime);
        }
        reply(res, doc);
    });

    srv.Get("/api/files/search", [](const Req& r, Res& res) {
        std::vector<files::Entry> results;
        bool truncated = false;
        std::string err;
        int status = 500;
        if (!files::searchEntries(r.get_param_value("path"), r.get_param_value("q"), results, truncated, &err, &status)) {
            return replyFilesError(res, err, status);
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("truncated", truncated);
        auto arr = doc.root().addArr("entries");
        for (const auto& e : results) {
            auto row = arr.pushObj();
            row.set("name", e.name)
               .set("path", e.path)
               .set("dir", e.dir)
               .set("hidden", e.hidden)
               .set("link", e.link)
               .set("size", e.size)
               .set("mtime", e.mtime);
        }
        reply(res, doc);
    });

    srv.Post("/api/files/mkdir", [](const Req& r, Res& res) {
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc || !bodyDoc.isObject()) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        if (!body["path"].isString() || !body["name"].isString()) {
            return replyError(res, "Missing path or name", 400);
        }
        std::string outPath, err;
        int status = 500;
        if (!files::makeDirectory(body.str("path"), body.str("name"), outPath, &err, &status)) {
            return replyFilesError(res, err, status);
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("path", outPath);
        reply(res, doc);
    });

    srv.Post("/api/files/rename", [](const Req& r, Res& res) {
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc || !bodyDoc.isObject()) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        if (!body["path"].isString() || !body["name"].isString()) {
            return replyError(res, "Missing path or name", 400);
        }
        std::string outPath, err;
        int status = 500;
        if (!files::renameEntry(body.str("path"), body.str("name"), outPath, &err, &status)) {
            return replyFilesError(res, err, status);
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("path", outPath);
        reply(res, doc);
    });

    srv.Post("/api/files/delete", [](const Req& r, Res& res) {
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc || !bodyDoc.isObject()) return replyError(res, "Invalid JSON body", 400);
        auto body = bodyDoc.root();
        auto pathsVal = body["paths"];
        if (!pathsVal.isArray()) return replyError(res, "Missing paths", 400);
        std::vector<std::string> paths;
        bool valid = true;
        pathsVal.forEachArray([&](JsonVal item) {
            if (!item.isString() || paths.size() >= files::kMaxDeleteEntries) {
                valid = false;
                return;
            }
            paths.push_back(item.str());
        });
        if (!valid) return replyError(res, "Invalid paths list", 400);
        size_t deleted = 0;
        std::string err;
        int status = 500;
        if (!files::deleteEntries(paths, /*permanent=*/false, deleted, &err, &status)) {
            return replyFilesError(res, err, status);
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("deleted", deleted);
        reply(res, doc);
    });

    auto transferRoute = [](http::Server& srv, const char* path, bool move) {
        srv.Post(path, [move](const Req& r, Res& res) {
            auto bodyDoc = parseBody(r.body);
            if (!bodyDoc || !bodyDoc.isObject()) return replyError(res, "Invalid JSON body", 400);
            auto body = bodyDoc.root();
            auto pathsVal = body["paths"];
            if (!pathsVal.isArray() || !body["destination"].isString()) {
                return replyError(res, "Missing paths or destination", 400);
            }
            std::vector<std::string> paths;
            bool valid = true;
            pathsVal.forEachArray([&](JsonVal item) {
                if (!item.isString() || paths.size() >= files::kMaxDeleteEntries) {
                    valid = false;
                    return;
                }
                paths.push_back(item.str());
            });
            if (!valid) return replyError(res, "Invalid paths list", 400);
            size_t count = 0;
            std::string err;
            int status = 500;
            const bool ok = move
                ? files::moveEntries(paths, body.str("destination"), count, &err, &status)
                : files::copyEntries(paths, body.str("destination"), count, &err, &status);
            if (!ok) return replyFilesError(res, err, status);
            auto doc = MutJsonDoc::object();
            doc.root().set(move ? "moved" : "copied", count);
            reply(res, doc);
        });
    };
    transferRoute(srv, "/api/files/copy", false);
    transferRoute(srv, "/api/files/move", true);

    srv.Post("/api/files/archive", [](const Req& r, Res& res) {
        auto bodyDoc = parseBody(r.body);
        if (!bodyDoc || !bodyDoc.isObject()) return replyError(res, "Invalid JSON body", 400);
        auto pathsVal = bodyDoc.root()["paths"];
        if (!pathsVal.isArray()) return replyError(res, "Missing paths", 400);
        std::vector<std::string> paths;
        bool valid = true;
        pathsVal.forEachArray([&](JsonVal item) {
            if (!item.isString() || paths.size() >= files::kMaxDeleteEntries) {
                valid = false;
                return;
            }
            paths.push_back(item.str());
        });
        if (!valid) return replyError(res, "Invalid paths list", 400);
        std::string zip, err;
        int status = 500;
        if (!files::buildArchive(paths, zip, &err, &status)) {
            return replyFilesError(res, err, status);
        }
        res.set_header("Content-Disposition", "attachment; filename=\"tailremote-files.zip\"");
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Content-Type-Options", "nosniff");
        res.set_content(std::move(zip), "application/zip");
    });
}

} // namespace tv::host_detail
