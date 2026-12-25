#pragma once
// Project DIVA FARC (FArc / FArC / FARC) unpacker, packer, and indexed table merger
// for gm_module_tbl.farc (gm_module_id.bin) & gm_customize_item_tbl.farc (gm_customize_item_id.bin).
//
// Compile with -DHAVE_ZLIB -lz for full gzip (FArC / compressed FARC) decompression support;
// works zero-dependency for uncompressed FArc / FARC and loose .bin/.txt tables without zlib.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef HAVE_ZLIB
#include <zlib.h>
#endif

namespace ftml {

namespace fs = std::filesystem;

static uint32_t ReadBE32(const std::vector<uint8_t>& b, size_t off) {
    if (off + 4 > b.size()) return 0;
    return ((uint32_t)b[off] << 24) | ((uint32_t)b[off + 1] << 16) |
           ((uint32_t)b[off + 2] << 8) | (uint32_t)b[off + 3];
}

static void AppendBE32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)((v >> 24) & 0xFFu));
    b.push_back((uint8_t)((v >> 16) & 0xFFu));
    b.push_back((uint8_t)((v >> 8) & 0xFFu));
    b.push_back((uint8_t)(v & 0xFFu));
}

#ifdef HAVE_ZLIB
static bool GunzipBytes(const uint8_t* src, size_t src_len, uint32_t expected_len, std::vector<uint8_t>& out) {
    z_stream zs{};
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return false;
    zs.next_in = const_cast<Bytef*>(src);
    zs.avail_in = (uInt)src_len;
    out.resize(expected_len > 0 ? expected_len : src_len * 4u + 64u);
    size_t total = 0;
    int ret = Z_OK;
    while (ret == Z_OK) {
        if (total >= out.size()) out.resize(out.size() * 2u + 256u);
        zs.next_out = out.data() + total;
        zs.avail_out = (uInt)(out.size() - total);
        ret = inflate(&zs, Z_NO_FLUSH);
        total = zs.total_out;
    }
    inflateEnd(&zs);
    if (ret != Z_STREAM_END) return false;
    out.resize(total);
    return true;
}
#endif

struct FarcEntry {
    std::string name;
    std::vector<uint8_t> data;
};

struct FarcArchive {
    std::vector<FarcEntry> entries;

    bool Load(const fs::path& path) {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) return false;
        auto sz = f.tellg();
        if (sz < 12) return false;
        std::vector<uint8_t> buf((size_t)sz);
        f.seekg(0, std::ios::beg);
        if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) return false;

        std::string magic(reinterpret_cast<const char*>(buf.data()), 4);
        bool is_farc_uncomp = (magic == "FArc");
        bool is_farc_gzip   = (magic == "FArC");
        bool is_farc_v3     = (magic == "FARC");
        if (!is_farc_uncomp && !is_farc_gzip && !is_farc_v3) return false;

        uint32_t header_size = ReadBE32(buf, 4);
        size_t hdr_end = 8u + (size_t)header_size;
        if (hdr_end > buf.size()) return false;

        size_t pos = 12u; // after magic(4) + header_size(4) + alignment(4)
        uint32_t v3_flags = 0;
        if (is_farc_v3) {
            if (buf.size() < 28) return false;
            v3_flags = ReadBE32(buf, 8);
            // FARC v3 header: magic(4), hdr_size(4), flags(4), pad(4), align(4), pad(4), entry_pad(4) -> entries at 28
            pos = 28u;
            if (v3_flags & 0x4u) {
                std::cerr << "[WARN] Encrypted FARC not supported: " << path.string() << "\n";
                return false;
            }
        }

        entries.clear();
        while (pos < hdr_end) {
            size_t nul = pos;
            while (nul < hdr_end && buf[nul] != 0) ++nul;
            if (nul >= hdr_end || nul == pos) break;
            std::string name(reinterpret_cast<const char*>(buf.data() + pos), nul - pos);
            pos = nul + 1;

            uint32_t off = 0, comp_sz = 0, uncomp_sz = 0;
            bool compressed = false;
            if (is_farc_uncomp) {
                if (pos + 8 > hdr_end) break;
                off = ReadBE32(buf, pos); pos += 4;
                uncomp_sz = ReadBE32(buf, pos); pos += 4;
                comp_sz = uncomp_sz;
            } else if (is_farc_gzip) {
                if (pos + 12 > hdr_end) break;
                off = ReadBE32(buf, pos); pos += 4;
                comp_sz = ReadBE32(buf, pos); pos += 4;
                uncomp_sz = ReadBE32(buf, pos); pos += 4;
                compressed = true;
            } else { // FARC v3
                if (pos + 16 > hdr_end) break;
                off = ReadBE32(buf, pos); pos += 4;
                comp_sz = ReadBE32(buf, pos); pos += 4;
                uncomp_sz = ReadBE32(buf, pos); pos += 4;
                uint32_t eflags = ReadBE32(buf, pos); pos += 4;
                compressed = ((eflags & 0x2u) != 0) || ((v3_flags & 0x2u) != 0);
            }

            if ((uint64_t)off + (uint64_t)comp_sz > buf.size()) return false;
            FarcEntry e;
            e.name = name;
            if (compressed && comp_sz >= 2 && buf[off] == 0x1fu && buf[off + 1] == 0x8bu) {
#ifdef HAVE_ZLIB
                if (!GunzipBytes(buf.data() + off, comp_sz, uncomp_sz, e.data)) {
                    std::cerr << "[WARN] Failed to gunzip FARC entry " << name << " in " << path.string() << "\n";
                    return false;
                }
#else
                std::cerr << "[WARN] Compressed FArC requires zlib build (-DHAVE_ZLIB -lz): " << path.string() << "\n";
                return false;
#endif
            } else {
                e.data.assign(buf.begin() + off, buf.begin() + off + comp_sz);
            }
            entries.push_back(std::move(e));
        }
        return !entries.empty();
    }

    bool SaveUncompressed(const fs::path& path) const {
        const uint32_t align = 16u;
        size_t table_sz = 4u; // alignment field inside header_size
        for (const auto& e : entries) {
            table_sz += e.name.size() + 1u + 8u;
        }
        size_t data_start = 8u + table_sz;
        data_start = (data_start + align - 1u) & ~(size_t)(align - 1u);

        std::vector<uint32_t> offs(entries.size(), 0);
        size_t cur = data_start;
        for (size_t i = 0; i < entries.size(); ++i) {
            offs[i] = (uint32_t)cur;
            cur += entries[i].data.size();
            cur = (cur + align - 1u) & ~(size_t)(align - 1u);
        }

        std::vector<uint8_t> out;
        out.reserve(cur);
        out.insert(out.end(), {'F', 'A', 'r', 'c'});
        AppendBE32(out, (uint32_t)table_sz);
        AppendBE32(out, align);
        for (size_t i = 0; i < entries.size(); ++i) {
            out.insert(out.end(), entries[i].name.begin(), entries[i].name.end());
            out.push_back(0);
            AppendBE32(out, offs[i]);
            AppendBE32(out, (uint32_t)entries[i].data.size());
        }
        while (out.size() < data_start) out.push_back(0x78u); // standard FArc padding byte

        for (size_t i = 0; i < entries.size(); ++i) {
            while (out.size() < offs[i]) out.push_back(0x78u);
            out.insert(out.end(), entries[i].data.begin(), entries[i].data.end());
        }
        while (out.size() % align != 0) out.push_back(0x78u);

        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (fs::exists(path, ec)) fs::remove(path, ec);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(reinterpret_cast<const char*>(out.data()), (std::streamsize)out.size());
        return (bool)f;
    }

    FarcEntry* Find(const std::string& name_lower) {
        for (auto& e : entries) {
            std::string low = e.name;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            if (low == name_lower) return &e;
        }
        return nullptr;
    }
};

// Merges indexed text tables (gm_module_id.bin with prefix="module", or
// gm_customize_item_id.bin with prefix="cstm_item"), deduplicating/overriding by `.id`
// so mod entries starting at module.0.* append cleanly instead of overwriting vanilla module.0!
static std::string MergeIndexedTableTexts(const std::string& prefix,
                                          const std::vector<std::string>& docs,
                                          size_t& out_count) {
    struct Rec {
        std::string id;
        std::map<std::string, std::string> fields; // suffix -> value (e.g. "id", "name", "chara")
    };
    std::vector<Rec> merged_recs;
    std::unordered_map<std::string, size_t> rec_by_id;
    std::map<std::string, std::string> globals;

    const std::string pfx_dot = prefix + ".";
    const std::string len_key = prefix + ".data_list.length";

    for (const auto& doc : docs) {
        std::map<int, std::map<std::string, std::string>> local_recs;
        std::istringstream iss(doc);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq);
            std::string v = line.substr(eq + 1);
            if (k == len_key) continue;

            if (k.size() > pfx_dot.size() && k.compare(0, pfx_dot.size(), pfx_dot) == 0) {
                size_t dot2 = k.find('.', pfx_dot.size());
                if (dot2 != std::string::npos) {
                    std::string idx_s = k.substr(pfx_dot.size(), dot2 - pfx_dot.size());
                    bool all_dig = !idx_s.empty();
                    for (char c : idx_s) if (!std::isdigit((unsigned char)c)) { all_dig = false; break; }
                    if (all_dig) {
                        int idx = std::stoi(idx_s);
                        std::string field = k.substr(dot2 + 1);
                        local_recs[idx][field] = v;
                        continue;
                    }
                }
            }
            globals[k] = v;
        }

        for (auto& kv : local_recs) {
            auto& fields = kv.second;
            auto id_it = fields.find("id");
            std::string id_str = (id_it != fields.end()) ? id_it->second : "";
            if (!id_str.empty()) {
                auto mit = rec_by_id.find(id_str);
                if (mit != rec_by_id.end()) {
                    for (const auto& fv : fields) merged_recs[mit->second].fields[fv.first] = fv.second;
                } else {
                    Rec r;
                    r.id = id_str;
                    r.fields = std::move(fields);
                    rec_by_id[id_str] = merged_recs.size();
                    merged_recs.push_back(std::move(r));
                }
            } else {
                Rec r;
                r.fields = std::move(fields);
                merged_recs.push_back(std::move(r));
            }
        }
    }

    std::ostringstream oss;
    for (const auto& kv : globals) {
        oss << kv.first << "=" << kv.second << "\n";
    }
    for (size_t i = 0; i < merged_recs.size(); ++i) {
        for (const auto& fv : merged_recs[i].fields) {
            oss << prefix << "." << i << "." << fv.first << "=" << fv.second << "\n";
        }
    }
    oss << len_key << "=" << merged_recs.size() << "\n";
    out_count = merged_recs.size();
    return oss.str();
}

static bool ExtractTableTextFromSource(const fs::path& src, const std::string& inner_bin_lower, std::string& text_out) {
    std::string ext = src.extension().string();
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    if (ext == ".farc") {
        FarcArchive arc;
        if (!arc.Load(src)) return false;
        FarcEntry* e = arc.Find(inner_bin_lower);
        if (!e) return false;
        text_out.assign(reinterpret_cast<const char*>(e->data.data()), e->data.size());
        return true;
    }
    std::ifstream f(src, std::ios::binary | std::ios::ate);
    if (!f) return false;
    auto sz = f.tellg();
    if (sz < 0) return false;
    text_out.resize((size_t)sz);
    f.seekg(0, std::ios::beg);
    return sz == 0 || (bool)f.read(text_out.data(), sz);
}

static bool MergeTableFarc(const fs::path& base_farc,
                           const fs::path& out_farc,
                           const std::vector<fs::path>& mod_sources,
                           const std::string& inner_bin_name,
                           const std::string& prefix,
                           std::string& summary_out) {
    FarcArchive arc;
    std::vector<std::string> docs;
    std::error_code ec;
    if (fs::exists(base_farc, ec) && arc.Load(base_farc)) {
        if (FarcEntry* e = arc.Find(inner_bin_name)) {
            docs.emplace_back(reinterpret_cast<const char*>(e->data.data()), e->data.size());
        }
    }
    size_t loaded_mods = 0;
    for (const auto& src : mod_sources) {
        std::string txt;
        if (ExtractTableTextFromSource(src, inner_bin_name, txt)) {
            docs.push_back(std::move(txt));
            ++loaded_mods;
        }
    }
    if (loaded_mods == 0) return false;

    size_t total_count = 0;
    std::string merged = MergeIndexedTableTexts(prefix, docs, total_count);

    FarcEntry* dst = arc.Find(inner_bin_name);
    if (dst) {
        dst->data.assign(merged.begin(), merged.end());
    } else {
        FarcEntry ne;
        ne.name = inner_bin_name;
        ne.data.assign(merged.begin(), merged.end());
        arc.entries.push_back(std::move(ne));
    }
    if (!arc.SaveUncompressed(out_farc)) return false;
    summary_out = std::to_string(total_count) + " " + prefix + " entries (FArc)";
    return true;
}

} // namespace ftml
