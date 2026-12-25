#pragma once
// Binary database mergers for Project DIVA Future Tone (CUSA05030) / MegaMix+ Classic DBs:
//   - mod_spr_db.bin -> rom/2d/spr_db.bin
//   - mod_aet_db.bin -> rom/2d/aet_db.bin
//   - mod_obj_db.bin -> rom/objset/obj_db.bin
//   - mod_tex_db.bin -> rom/objset/tex_db.bin
//
// All binary layouts verified directly against FT (CUSA05030) eboot.bin parsers:
//   SprDb::parse (0x691d10), AetDb::parse (0x1cb480),
//   ObjDb::parse (0x4ad8d3), TexDb::parse (0x6ec6e7).

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace ftml {

namespace fs = std::filesystem;

static bool ReadAllBytes(const fs::path& p, std::vector<uint8_t>& out) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return false;
    auto sz = f.tellg();
    if (sz < 0) return false;
    out.resize((size_t)sz);
    f.seekg(0, std::ios::beg);
    return sz == 0 || (bool)f.read(reinterpret_cast<char*>(out.data()), sz);
}

static bool WriteAllBytes(const fs::path& p, const std::vector<uint8_t>& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    if (fs::exists(p, ec)) fs::remove(p, ec); // break hardlink to base game file
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    if (!data.empty()) {
        f.write(reinterpret_cast<const char*>(data.data()), (std::streamsize)data.size());
    }
    return (bool)f;
}

static uint32_t ReadU32(const std::vector<uint8_t>& buf, size_t off) {
    if (off + 4 > buf.size()) return 0;
    uint32_t v = 0;
    std::memcpy(&v, buf.data() + off, 4);
    return v;
}

static void AppendU32(std::vector<uint8_t>& buf, uint32_t v) {
    size_t pos = buf.size();
    buf.resize(pos + 4);
    std::memcpy(buf.data() + pos, &v, 4);
}

static std::string ReadCStr(const std::vector<uint8_t>& buf, uint32_t off) {
    if (off == 0 || off >= buf.size()) return "";
    size_t end = off;
    while (end < buf.size() && buf[end] != 0) ++end;
    return std::string(reinterpret_cast<const char*>(buf.data() + off), end - off);
}

struct StringPool {
    std::unordered_map<std::string, uint32_t> map;
    std::vector<uint8_t> data;
    uint32_t base_offset = 0;

    void Init(uint32_t base) {
        map.clear();
        data.clear();
        base_offset = base;
    }

    uint32_t Add(const std::string& s, bool allow_null = false) {
        if (allow_null && s.empty()) return 0;
        auto it = map.find(s);
        if (it != map.end()) return it->second;
        uint32_t off = base_offset + (uint32_t)data.size();
        data.insert(data.end(), s.begin(), s.end());
        data.push_back(0);
        map[s] = off;
        return off;
    }

    void PadAlign(size_t align = 16) {
        while ((base_offset + data.size()) % align != 0) data.push_back(0);
    }
};

// ============================================================================
// 1. spr_db.bin (Header: 16B, Set: 16B, Sprite/Tex: 12B)
// ============================================================================
struct SprSetRec {
    uint32_t id = 0;
    std::string name;
    std::string filename;
    uint32_t index = 0;
};

struct SprEntryRec {
    uint32_t id = 0;
    std::string name;
    uint16_t local_idx = 0;   // bits[15:0]
    uint16_t set_idx = 0;     // classic: 12-bit [27:16] (<=4096); extended: 15-bit [30:16] (<=32768)
    bool is_texture = false;  // classic: bit 28 (0x10000000); extended: bit 31 (0x80000000)
};

struct SprDb {
    std::vector<SprSetRec> sets;
    std::vector<SprEntryRec> sprites;
    std::unordered_map<uint32_t, size_t> set_by_id;
    std::unordered_map<uint32_t, size_t> spr_by_id;

    bool LoadAndMerge(const fs::path& path) {
        std::vector<uint8_t> buf;
        if (!ReadAllBytes(path, buf) || buf.size() < 16) return false;
        uint32_t set_cnt = ReadU32(buf, 0);
        uint32_t sets_off = ReadU32(buf, 4);
        uint32_t spr_cnt = ReadU32(buf, 8);
        uint32_t sprs_off = ReadU32(buf, 12);
        if ((uint64_t)sets_off + (uint64_t)set_cnt * 16 > buf.size()) return false;
        if ((uint64_t)sprs_off + (uint64_t)spr_cnt * 12 > buf.size()) return false;

        bool is_ext_file = (set_cnt > 4096u);
        std::unordered_map<uint32_t, uint32_t> local_to_merged_set;
        for (uint32_t i = 0; i < set_cnt; ++i) {
            size_t o = sets_off + (size_t)i * 16;
            SprSetRec rec;
            rec.id = ReadU32(buf, o + 0);
            rec.name = ReadCStr(buf, ReadU32(buf, o + 4));
            rec.filename = ReadCStr(buf, ReadU32(buf, o + 8));
            uint32_t local_idx = ReadU32(buf, o + 12);

            auto it = set_by_id.find(rec.id);
            uint32_t merged_idx = 0;
            if (it != set_by_id.end()) {
                merged_idx = (uint32_t)it->second;
                rec.index = merged_idx;
                sets[merged_idx] = rec;
            } else {
                merged_idx = (uint32_t)sets.size();
                rec.index = merged_idx;
                set_by_id[rec.id] = merged_idx;
                sets.push_back(rec);
            }
            local_to_merged_set[local_idx] = merged_idx;
            local_to_merged_set[i] = merged_idx;
        }

        for (uint32_t i = 0; i < spr_cnt; ++i) {
            size_t o = sprs_off + (size_t)i * 12;
            SprEntryRec rec;
            rec.id = ReadU32(buf, o + 0);
            rec.name = ReadCStr(buf, ReadU32(buf, o + 4));
            uint32_t info = ReadU32(buf, o + 8);
            rec.local_idx = (uint16_t)(info & 0xFFFFu);

            uint32_t old_set_idx = 0;
            if (is_ext_file || (info & 0x80000000u)) {
                rec.is_texture = (info & 0x80000000u) != 0;
                old_set_idx = (info >> 16) & 0x7FFFu;
            } else {
                rec.is_texture = (info & 0x10000000u) != 0;
                old_set_idx = (info >> 16) & 0x0FFFu;
            }

            auto mit = local_to_merged_set.find(old_set_idx);
            if (mit != local_to_merged_set.end()) {
                rec.set_idx = (uint16_t)(mit->second & 0x7FFFu);
            } else {
                rec.set_idx = (uint16_t)(old_set_idx & 0x7FFFu);
            }

            auto sit = spr_by_id.find(rec.id);
            if (sit != spr_by_id.end()) {
                sprites[sit->second] = rec;
            } else {
                spr_by_id[rec.id] = sprites.size();
                sprites.push_back(rec);
            }
        }
        return true;
    }

    bool Save(const fs::path& path) const {
        if (sets.size() > 32768u) {
            std::cerr << "[ERR] spr_db.bin exceeds 32768 sprite sets (" << sets.size() << ")\n";
            return false;
        }
        const bool use_extended = (sets.size() > 4096u);
        uint32_t sets_off = 16;
        uint32_t sprs_off = sets_off + (uint32_t)sets.size() * 16;
        uint32_t strs_off = sprs_off + (uint32_t)sprites.size() * 12;

        StringPool pool;
        pool.Init(strs_off);

        std::vector<uint8_t> out;
        out.reserve(strs_off + sets.size() * 32 + sprites.size() * 32);
        AppendU32(out, (uint32_t)sets.size());
        AppendU32(out, sets_off);
        AppendU32(out, (uint32_t)sprites.size());
        AppendU32(out, sprs_off);

        for (size_t i = 0; i < sets.size(); ++i) {
            AppendU32(out, sets[i].id);
            AppendU32(out, pool.Add(sets[i].name));
            AppendU32(out, pool.Add(sets[i].filename));
            AppendU32(out, (uint32_t)i);
        }
        for (const auto& sp : sprites) {
            uint32_t info = (uint32_t)sp.local_idx;
            if (use_extended) {
                info |= (((uint32_t)sp.set_idx & 0x7FFFu) << 16);
                if (sp.is_texture) info |= 0x80000000u;
            } else {
                info |= (((uint32_t)sp.set_idx & 0x0FFFu) << 16);
                if (sp.is_texture) info |= 0x10000000u;
            }
            AppendU32(out, sp.id);
            AppendU32(out, pool.Add(sp.name));
            AppendU32(out, info);
        }
        pool.PadAlign(16);
        out.insert(out.end(), pool.data.begin(), pool.data.end());
        return WriteAllBytes(path, out);
    }
};

// ============================================================================
// 2. aet_db.bin (Header: 16B, Set: 20B, Scene: 12B)
// ============================================================================
struct AetSetRec {
    uint32_t id = 0;
    std::string name;
    std::string filename;
    uint32_t index = 0;
    uint32_t sprite_set_id = 0;
};

struct AetSceneRec {
    uint32_t id = 0;
    std::string name;
    uint32_t info = 0; // bits[15:0]=scene_idx, bits[31:16]=set_idx
};

struct AetDb {
    std::vector<AetSetRec> sets;
    std::vector<AetSceneRec> scenes;
    std::unordered_map<uint32_t, size_t> set_by_id;
    std::unordered_map<uint32_t, size_t> scene_by_id;

    bool LoadAndMerge(const fs::path& path) {
        std::vector<uint8_t> buf;
        if (!ReadAllBytes(path, buf) || buf.size() < 16) return false;
        uint32_t set_cnt = ReadU32(buf, 0);
        uint32_t sets_off = ReadU32(buf, 4);
        uint32_t sc_cnt = ReadU32(buf, 8);
        uint32_t scs_off = ReadU32(buf, 12);
        if ((uint64_t)sets_off + (uint64_t)set_cnt * 20 > buf.size()) return false;
        if ((uint64_t)scs_off + (uint64_t)sc_cnt * 12 > buf.size()) return false;

        std::unordered_map<uint32_t, uint32_t> local_to_merged_set;
        for (uint32_t i = 0; i < set_cnt; ++i) {
            size_t o = sets_off + (size_t)i * 20;
            AetSetRec rec;
            rec.id = ReadU32(buf, o + 0);
            rec.name = ReadCStr(buf, ReadU32(buf, o + 4));
            rec.filename = ReadCStr(buf, ReadU32(buf, o + 8));
            uint32_t local_idx = ReadU32(buf, o + 12);
            rec.sprite_set_id = ReadU32(buf, o + 16);

            auto it = set_by_id.find(rec.id);
            uint32_t merged_idx = 0;
            if (it != set_by_id.end()) {
                merged_idx = (uint32_t)it->second;
                rec.index = merged_idx;
                sets[merged_idx] = rec;
            } else {
                merged_idx = (uint32_t)sets.size();
                rec.index = merged_idx;
                set_by_id[rec.id] = merged_idx;
                sets.push_back(rec);
            }
            local_to_merged_set[local_idx] = merged_idx;
            local_to_merged_set[i] = merged_idx;
        }

        for (uint32_t i = 0; i < sc_cnt; ++i) {
            size_t o = scs_off + (size_t)i * 12;
            AetSceneRec rec;
            rec.id = ReadU32(buf, o + 0);
            rec.name = ReadCStr(buf, ReadU32(buf, o + 4));
            uint32_t info = ReadU32(buf, o + 8);
            uint32_t old_set_idx = (info >> 16) & 0xFFFFu;
            auto mit = local_to_merged_set.find(old_set_idx);
            if (mit != local_to_merged_set.end()) {
                info = (info & 0xFFFFu) | ((mit->second & 0xFFFFu) << 16);
            }
            rec.info = info;

            auto sit = scene_by_id.find(rec.id);
            if (sit != scene_by_id.end()) {
                scenes[sit->second] = rec;
            } else {
                scene_by_id[rec.id] = scenes.size();
                scenes.push_back(rec);
            }
        }
        return true;
    }

    bool Save(const fs::path& path) const {
        uint32_t sets_off = 16;
        uint32_t scs_off = sets_off + (uint32_t)sets.size() * 20;
        uint32_t strs_off = scs_off + (uint32_t)scenes.size() * 12;

        StringPool pool;
        pool.Init(strs_off);

        std::vector<uint8_t> out;
        out.reserve(strs_off + sets.size() * 32 + scenes.size() * 32);
        AppendU32(out, (uint32_t)sets.size());
        AppendU32(out, sets_off);
        AppendU32(out, (uint32_t)scenes.size());
        AppendU32(out, scs_off);

        for (size_t i = 0; i < sets.size(); ++i) {
            AppendU32(out, sets[i].id);
            AppendU32(out, pool.Add(sets[i].name));
            AppendU32(out, pool.Add(sets[i].filename));
            AppendU32(out, (uint32_t)i);
            AppendU32(out, sets[i].sprite_set_id);
        }
        for (const auto& sc : scenes) {
            AppendU32(out, sc.id);
            AppendU32(out, pool.Add(sc.name));
            AppendU32(out, sc.info);
        }
        pool.PadAlign(16);
        out.insert(out.end(), pool.data.begin(), pool.data.end());
        return WriteAllBytes(path, out);
    }
};

// ============================================================================
// 3. obj_db.bin (Header: 28B, ObjectSet: 36B, Object: 8B)
// ============================================================================
struct ObjSetRec {
    std::string name;
    uint32_t id = 0;
    std::string obj_filename;
    std::string tex_filename;
    std::string archive_filename; // nullable (0 offset if empty)
    uint32_t unk[4] = {0, 0, 0, 0};
};

struct ObjEntryRec {
    uint32_t id = 0;
    std::string name;
};

struct ObjDb {
    uint32_t max_id = 0;
    uint32_t reserved[2] = {0, 0};
    std::vector<ObjSetRec> sets;
    std::vector<ObjEntryRec> objs;
    std::unordered_map<uint32_t, size_t> set_by_id;
    std::unordered_map<uint32_t, size_t> obj_by_id;

    bool LoadAndMerge(const fs::path& path, bool is_base) {
        std::vector<uint8_t> buf;
        if (!ReadAllBytes(path, buf) || buf.size() < 28) return false;
        uint32_t set_cnt = ReadU32(buf, 0);
        uint32_t file_max_id = ReadU32(buf, 4);
        uint32_t sets_off = ReadU32(buf, 8);
        uint32_t obj_cnt = ReadU32(buf, 12);
        uint32_t objs_off = ReadU32(buf, 16);
        if (is_base) {
            reserved[0] = ReadU32(buf, 20);
            reserved[1] = ReadU32(buf, 24);
        }
        if (file_max_id > max_id) max_id = file_max_id;
        if ((uint64_t)sets_off + (uint64_t)set_cnt * 36 > buf.size()) return false;
        if ((uint64_t)objs_off + (uint64_t)obj_cnt * 8 > buf.size()) return false;

        for (uint32_t i = 0; i < set_cnt; ++i) {
            size_t o = sets_off + (size_t)i * 36;
            ObjSetRec rec;
            rec.name = ReadCStr(buf, ReadU32(buf, o + 0));
            rec.id = ReadU32(buf, o + 4);
            rec.obj_filename = ReadCStr(buf, ReadU32(buf, o + 8));
            rec.tex_filename = ReadCStr(buf, ReadU32(buf, o + 12));
            uint32_t arc_off = ReadU32(buf, o + 16);
            rec.archive_filename = arc_off ? ReadCStr(buf, arc_off) : "";
            rec.unk[0] = ReadU32(buf, o + 20);
            rec.unk[1] = ReadU32(buf, o + 24);
            rec.unk[2] = ReadU32(buf, o + 28);
            rec.unk[3] = ReadU32(buf, o + 32);
            if (rec.id > max_id) max_id = rec.id;

            auto it = set_by_id.find(rec.id);
            if (it != set_by_id.end()) {
                sets[it->second] = rec;
            } else {
                set_by_id[rec.id] = sets.size();
                sets.push_back(rec);
            }
        }

        for (uint32_t i = 0; i < obj_cnt; ++i) {
            size_t o = objs_off + (size_t)i * 8;
            ObjEntryRec rec;
            rec.id = ReadU32(buf, o + 0);
            rec.name = ReadCStr(buf, ReadU32(buf, o + 4));

            auto it = obj_by_id.find(rec.id);
            if (it != obj_by_id.end()) {
                objs[it->second] = rec;
            } else {
                obj_by_id[rec.id] = objs.size();
                objs.push_back(rec);
            }
        }
        return true;
    }

    bool Save(const fs::path& path) const {
        uint32_t sets_off = 32; // 16-byte aligned after 28-byte header
        uint32_t objs_off = sets_off + (uint32_t)sets.size() * 36;
        uint32_t strs_off = objs_off + (uint32_t)objs.size() * 8;

        StringPool pool;
        pool.Init(strs_off);

        std::vector<uint8_t> out;
        out.reserve(strs_off + sets.size() * 48 + objs.size() * 24);
        AppendU32(out, (uint32_t)sets.size());
        AppendU32(out, max_id);
        AppendU32(out, sets_off);
        AppendU32(out, (uint32_t)objs.size());
        AppendU32(out, objs_off);
        AppendU32(out, reserved[0]);
        AppendU32(out, reserved[1]);
        AppendU32(out, 0); // pad to 32 bytes

        for (const auto& s : sets) {
            AppendU32(out, pool.Add(s.name));
            AppendU32(out, s.id);
            AppendU32(out, pool.Add(s.obj_filename));
            AppendU32(out, pool.Add(s.tex_filename));
            AppendU32(out, pool.Add(s.archive_filename, true));
            AppendU32(out, s.unk[0]);
            AppendU32(out, s.unk[1]);
            AppendU32(out, s.unk[2]);
            AppendU32(out, s.unk[3]);
        }
        for (const auto& ob : objs) {
            AppendU32(out, ob.id);
            AppendU32(out, pool.Add(ob.name));
        }
        pool.PadAlign(16);
        out.insert(out.end(), pool.data.begin(), pool.data.end());
        return WriteAllBytes(path, out);
    }
};

// ============================================================================
// 4. tex_db.bin (Header: 8B, Texture: 8B)
// ============================================================================
struct TexEntryRec {
    uint32_t id = 0;
    std::string name;
};

struct TexDb {
    std::vector<TexEntryRec> textures;
    std::unordered_map<uint32_t, size_t> tex_by_id;

    bool LoadAndMerge(const fs::path& path) {
        std::vector<uint8_t> buf;
        if (!ReadAllBytes(path, buf) || buf.size() < 8) return false;
        uint32_t cnt = ReadU32(buf, 0);
        uint32_t off = ReadU32(buf, 4);
        if ((uint64_t)off + (uint64_t)cnt * 8 > buf.size()) return false;

        for (uint32_t i = 0; i < cnt; ++i) {
            size_t o = off + (size_t)i * 8;
            TexEntryRec rec;
            rec.id = ReadU32(buf, o + 0);
            rec.name = ReadCStr(buf, ReadU32(buf, o + 4));

            auto it = tex_by_id.find(rec.id);
            if (it != tex_by_id.end()) {
                textures[it->second] = rec;
            } else {
                tex_by_id[rec.id] = textures.size();
                textures.push_back(rec);
            }
        }
        return true;
    }

    bool Save(const fs::path& path) const {
        uint32_t off = 16; // 16-byte aligned after 8-byte header
        uint32_t strs_off = off + (uint32_t)textures.size() * 8;

        StringPool pool;
        pool.Init(strs_off);

        std::vector<uint8_t> out;
        out.reserve(strs_off + textures.size() * 24);
        AppendU32(out, (uint32_t)textures.size());
        AppendU32(out, off);
        AppendU32(out, 0);
        AppendU32(out, 0);

        for (const auto& t : textures) {
            AppendU32(out, t.id);
            AppendU32(out, pool.Add(t.name));
        }
        pool.PadAlign(16);
        out.insert(out.end(), pool.data.begin(), pool.data.end());
        return WriteAllBytes(path, out);
    }
};

// ============================================================================
// 5. mot_db.bin (Header: 64B, MotionSet: 16B, MotionSetIds: 4B[], BoneNames: 4B[])
//    Verified against FT CUSA05030 MotDb::parse (0x4765c1..0x476738).
// ============================================================================
struct MotSetRec {
    uint32_t id = 0;
    std::string name;
    std::vector<std::string> mot_names;
    std::vector<uint32_t> mot_ids;
};

struct MotDb {
    uint32_t version = 1;
    uint32_t header_tail[10] = {0};
    std::vector<MotSetRec> sets;
    std::unordered_map<uint32_t, size_t> set_by_id;
    std::vector<std::string> bone_names;
    std::unordered_map<std::string, size_t> bone_by_name;

    bool LoadAndMerge(const fs::path& path, bool is_base) {
        std::vector<uint8_t> buf;
        if (!ReadAllBytes(path, buf) || buf.size() < 64) return false;
        uint32_t ver = ReadU32(buf, 0);
        if (ver >= 0x100u) return false;
        uint32_t sets_off   = ReadU32(buf, 4);
        uint32_t setids_off = ReadU32(buf, 8);
        uint32_t set_cnt    = ReadU32(buf, 12);
        uint32_t bones_off  = ReadU32(buf, 16);
        uint32_t bone_cnt   = ReadU32(buf, 20);
        if (is_base) {
            version = ver;
            for (int k = 0; k < 10; ++k) header_tail[k] = ReadU32(buf, 24 + (size_t)k * 4);
        }
        if ((uint64_t)sets_off + (uint64_t)set_cnt * 16 > buf.size()) return false;
        if (setids_off && (uint64_t)setids_off + (uint64_t)set_cnt * 4 > buf.size()) return false;
        if (bones_off && (uint64_t)bones_off + (uint64_t)bone_cnt * 4 > buf.size()) return false;

        for (uint32_t i = 0; i < set_cnt; ++i) {
            size_t o = sets_off + (size_t)i * 16;
            MotSetRec rec;
            rec.id = setids_off ? ReadU32(buf, setids_off + (size_t)i * 4) : i;
            rec.name = ReadCStr(buf, ReadU32(buf, o + 0));
            uint32_t names_off = ReadU32(buf, o + 4);
            uint32_t mcnt      = ReadU32(buf, o + 8);
            uint32_t ids_off   = ReadU32(buf, o + 12);
            if (mcnt > 0 && names_off && (uint64_t)names_off + (uint64_t)mcnt * 4 <= buf.size()) {
                rec.mot_names.reserve(mcnt);
                for (uint32_t j = 0; j < mcnt; ++j) {
                    rec.mot_names.push_back(ReadCStr(buf, ReadU32(buf, names_off + (size_t)j * 4)));
                }
            }
            if (mcnt > 0 && ids_off && (uint64_t)ids_off + (uint64_t)mcnt * 4 <= buf.size()) {
                rec.mot_ids.reserve(mcnt);
                for (uint32_t j = 0; j < mcnt; ++j) {
                    rec.mot_ids.push_back(ReadU32(buf, ids_off + (size_t)j * 4));
                }
            }
            auto it = set_by_id.find(rec.id);
            if (it != set_by_id.end()) {
                sets[it->second] = std::move(rec);
            } else {
                set_by_id[rec.id] = sets.size();
                sets.push_back(std::move(rec));
            }
        }

        if (bones_off && bone_cnt > 0) {
            for (uint32_t i = 0; i < bone_cnt; ++i) {
                std::string bn = ReadCStr(buf, ReadU32(buf, bones_off + (size_t)i * 4));
                if (!bn.empty() && bone_by_name.find(bn) == bone_by_name.end()) {
                    bone_by_name[bn] = bone_names.size();
                    bone_names.push_back(std::move(bn));
                }
            }
        }
        return true;
    }

    bool Save(const fs::path& path) const {
        // Layout:
        //   [0x00..0x3f] 64-byte header
        //   [sets_off]   (sets.size() + 1) * 16 bytes (null-terminated sentinel)
        //   [setids_off] sets.size() * 4 bytes
        //   [bones_off]  bone_names.size() * 4 bytes
        //   [per-set mot_names_off[] and mot_ids_off[]]
        //   [string pool]
        uint32_t sets_off = 64;
        uint32_t setids_off = sets_off + (uint32_t)(sets.size() + 1) * 16;
        uint32_t bones_off = setids_off + (uint32_t)sets.size() * 4;
        uint32_t arrays_off = bones_off + (uint32_t)bone_names.size() * 4;

        std::vector<uint32_t> per_set_names_off(sets.size(), 0);
        std::vector<uint32_t> per_set_ids_off(sets.size(), 0);
        uint32_t cur = arrays_off;
        for (size_t i = 0; i < sets.size(); ++i) {
            size_t mcnt = sets[i].mot_names.size();
            if (mcnt > 0) {
                per_set_names_off[i] = cur;
                cur += (uint32_t)mcnt * 4;
            }
            if (!sets[i].mot_ids.empty()) {
                per_set_ids_off[i] = cur;
                cur += (uint32_t)sets[i].mot_ids.size() * 4;
            }
        }
        uint32_t strs_off = cur;

        StringPool pool;
        pool.Init(strs_off);

        std::vector<uint8_t> out;
        out.reserve(strs_off + sets.size() * 64 + bone_names.size() * 16);
        AppendU32(out, version);
        AppendU32(out, sets_off);
        AppendU32(out, setids_off);
        AppendU32(out, (uint32_t)sets.size());
        AppendU32(out, bone_names.empty() ? 0u : bones_off);
        AppendU32(out, (uint32_t)bone_names.size());
        for (int k = 0; k < 10; ++k) AppendU32(out, header_tail[k]);

        for (size_t i = 0; i < sets.size(); ++i) {
            AppendU32(out, pool.Add(sets[i].name));
            AppendU32(out, per_set_names_off[i]);
            AppendU32(out, (uint32_t)sets[i].mot_names.size());
            AppendU32(out, per_set_ids_off[i]);
        }
        // Null sentinel set
        for (int k = 0; k < 4; ++k) AppendU32(out, 0);

        for (const auto& s : sets) AppendU32(out, s.id);
        for (const auto& bn : bone_names) AppendU32(out, pool.Add(bn));

        for (size_t i = 0; i < sets.size(); ++i) {
            for (const auto& mn : sets[i].mot_names) AppendU32(out, pool.Add(mn));
            for (uint32_t mid : sets[i].mot_ids) AppendU32(out, mid);
        }
        pool.PadAlign(16);
        out.insert(out.end(), pool.data.begin(), pool.data.end());
        return WriteAllBytes(path, out);
    }
};

// Dispatcher for supported binary mod_*.bin databases.
// Returns true if target_rel is a supported binary DB and was merged successfully.
static bool MergeBinaryDb(const std::string& target_rel,
                          const fs::path& target_path,
                          const std::vector<fs::path>& mod_sources,
                          std::string& summary_out) {
    std::string fname = fs::path(target_rel).filename().string();
    for (char& c : fname) c = (char)std::tolower((unsigned char)c);

    std::error_code ec;
    if (fname == "spr_db.bin") {
        SprDb db;
        if (fs::exists(target_path, ec)) db.LoadAndMerge(target_path);
        size_t ok = 0;
        for (const auto& src : mod_sources) {
            if (db.LoadAndMerge(src)) ++ok;
        }
        if (ok == 0 || !db.Save(target_path)) return false;
        summary_out = std::to_string(db.sets.size()) + " sets, " + std::to_string(db.sprites.size()) + " sprites" + (db.sets.size() > 4096u ? " [extended 32768-set format]" : "");
        return true;
    }
    if (fname == "aet_db.bin") {
        AetDb db;
        if (fs::exists(target_path, ec)) db.LoadAndMerge(target_path);
        size_t ok = 0;
        for (const auto& src : mod_sources) {
            if (db.LoadAndMerge(src)) ++ok;
        }
        if (ok == 0 || !db.Save(target_path)) return false;
        summary_out = std::to_string(db.sets.size()) + " sets, " + std::to_string(db.scenes.size()) + " scenes";
        return true;
    }
    if (fname == "obj_db.bin") {
        ObjDb db;
        if (fs::exists(target_path, ec)) db.LoadAndMerge(target_path, true);
        size_t ok = 0;
        for (const auto& src : mod_sources) {
            if (db.LoadAndMerge(src, false)) ++ok;
        }
        if (ok == 0 || !db.Save(target_path)) return false;
        summary_out = std::to_string(db.sets.size()) + " sets, " + std::to_string(db.objs.size()) + " objs";
        return true;
    }
    if (fname == "tex_db.bin") {
        TexDb db;
        if (fs::exists(target_path, ec)) db.LoadAndMerge(target_path);
        size_t ok = 0;
        for (const auto& src : mod_sources) {
            if (db.LoadAndMerge(src)) ++ok;
        }
        if (ok == 0 || !db.Save(target_path)) return false;
        summary_out = std::to_string(db.textures.size()) + " textures";
        return true;
    }
    if (fname == "mot_db.bin") {
        MotDb db;
        if (fs::exists(target_path, ec)) db.LoadAndMerge(target_path, true);
        size_t ok = 0;
        for (const auto& src : mod_sources) {
            if (db.LoadAndMerge(src, false)) ++ok;
        }
        if (ok == 0 || !db.Save(target_path)) return false;
        summary_out = std::to_string(db.sets.size()) + " motion sets, " + std::to_string(db.bone_names.size()) + " bones";
        return true;
    }
    return false;
}

} // namespace ftml
