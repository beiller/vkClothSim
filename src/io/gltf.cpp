#include "gltf.hpp"

#include "anim.hpp"
#include "assets.hpp"
#include "ecs_ops.hpp"
#include "math.hpp"
#include "stb_image.h"
#include "tiny_gltf_v3.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <vector>

namespace {

std::string s(tg3_str v) {
    return v.data ? std::string(v.data, v.len) : std::string();
}

int32_t fsExists(const char* p, uint32_t len, void*) {
    return std::filesystem::exists(std::string(p, len)) ? 1 : 0;
}

int32_t fsRead(uint8_t** out, uint64_t* size, const char* p, uint32_t len, void*) {
    std::ifstream f(std::string(p, len), std::ios::binary);
    if (!f)
        return 0;
    const std::vector<uint8_t> v((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto* buf = (uint8_t*)std::malloc(std::max<size_t>(v.size(), 1));
    std::memcpy(buf, v.data(), v.size());
    *out = buf;
    *size = v.size();
    return 1;
}

void fsFree(uint8_t* d, uint64_t, void*) {
    std::free(d);
}

std::vector<uint8_t> b64Decode(const std::string& in) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == '+')
            return 62;
        if (c == '/')
            return 63;
        return -1;
    };
    std::vector<uint8_t> out;
    uint32_t acc = 0;
    int n = 0;
    for (char c : in) {
        const int v = val(c);
        if (v < 0)
            continue;
        acc = (acc << 6) | v;
        if (++n == 4) {
            out.insert(out.end(), {(uint8_t)((acc >> 16) & 0xff), (uint8_t)((acc >> 8) & 0xff), (uint8_t)(acc & 0xff)});
            n = 0;
        }
    }
    if (n == 3)
        out.insert(out.end(), {(uint8_t)((acc >> 10) & 0xff), (uint8_t)((acc >> 2) & 0xff)});
    else if (n == 2)
        out.push_back((uint8_t)((acc >> 4) & 0xff));
    return out;
}

bool parseGltfFile(const std::string& path, tg3_model& model, std::string& fileBase, std::string& baseDir,
                   std::string& fileId, std::string& err) {
    const std::string file = assetsRoot() + "/" + path;
    if (!std::filesystem::exists(file)) {
        err = "gltf file not found: " + path;
        return false;
    }
    std::ifstream f(file, std::ios::binary);
    if (!f) {
        err = "gltf file unreadable: " + path;
        return false;
    }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    baseDir = std::filesystem::path(file).parent_path().string();
    fileBase = std::filesystem::path(file).stem().string();
    fileId = file;

    tg3_parse_options opt;
    tg3_parse_options_init(&opt);
    opt.fs.file_exists = fsExists;
    opt.fs.read_file = fsRead;
    opt.fs.free_file = fsFree;

    tg3_error_stack es;
    tg3_error_stack_init(&es);
    const tg3_error_code rc =
        tg3_parse_auto(&model, &es, bytes.data(), bytes.size(), baseDir.c_str(), (uint32_t)baseDir.size(), &opt);
    if (rc != TG3_OK) {
        err = es.count && es.entries ? es.entries[0].message : "gltf parse failed";
        return false;
    }
    for (uint32_t i = 0; i < model.extensions_required_count; ++i)
        if (s(model.extensions_required[i]) == "KHR_draco_mesh_compression") {
            err = "DRACO-compressed gltf is not supported";
            tg3_model_free(&model);
            return false;
        }
    if (!model.scenes_count) {
        err = "gltf has no scene";
        tg3_model_free(&model);
        return false;
    }
    return true;
}

bool decodeImage(const tg3_model& m, int32_t imgIdx, const std::string& baseDir, std::vector<uint8_t>& out, int& outW,
                 int& outH, bool srgb) {
    if (imgIdx < 0 || (uint32_t)imgIdx >= m.images_count)
        return false;
    const tg3_image& img = m.images[imgIdx];
    std::vector<uint8_t> file;
    bool embedded = false;
    if (img.buffer_view >= 0 && (uint32_t)img.buffer_view < m.buffer_views_count) {
        const tg3_buffer_view& bv = m.buffer_views[img.buffer_view];
        if ((uint32_t)bv.buffer >= m.buffers_count)
            return false;
        const tg3_buffer& buf = m.buffers[bv.buffer];
        if (bv.byte_offset + bv.byte_length > buf.data.count)
            return false;
        file.assign(buf.data.data + bv.byte_offset, buf.data.data + bv.byte_offset + bv.byte_length);
        embedded = true;
    } else if (img.uri.data && strncmp(img.uri.data, "data:", 5) == 0) {
        const std::string uri = s(img.uri);
        const size_t comma = uri.find(',');
        if (comma == std::string::npos || !uri.contains("base64"))
            return false;
        file = b64Decode(uri.substr(comma + 1));
        embedded = true;
    } else if (img.uri.data) {
        TextureData td;
        if (!loadTexture(baseDir + "/" + s(img.uri), td, false))
            return false;
        out = std::move(td.rgba);
        outW = td.w;
        outH = td.h;
    } else {
        return false;
    }
    if (embedded) {
        stbi_set_flip_vertically_on_load(0);
        int w = 0, h = 0, ch = 0;
        unsigned char* px = stbi_load_from_memory(file.data(), (int)file.size(), &w, &h, &ch, 4);
        if (!px)
            return false;
        out.assign(px, px + (size_t)w * h * 4);
        stbi_image_free(px);
        outW = w;
        outH = h;
    }
    // data textures (normal, metallicRoughness, occlusion) are already linear: must not be decoded
    if (srgb)
        linearizeRgba(out);
    return true;
}

int compSize(int ct) {
    switch (ct) {
    case TG3_COMPONENT_TYPE_BYTE:
    case TG3_COMPONENT_TYPE_UNSIGNED_BYTE:
        return 1;
    case TG3_COMPONENT_TYPE_SHORT:
    case TG3_COMPONENT_TYPE_UNSIGNED_SHORT:
        return 2;
    case TG3_COMPONENT_TYPE_INT:
    case TG3_COMPONENT_TYPE_UNSIGNED_INT:
    case TG3_COMPONENT_TYPE_FLOAT:
        return 4;
    case TG3_COMPONENT_TYPE_DOUBLE:
        return 8;
    default:
        break;
    }
    return 0;
}

int typeComps(int t) {
    switch (t) {
    case TG3_TYPE_SCALAR:
        return 1;
    case TG3_TYPE_VEC2:
        return 2;
    case TG3_TYPE_VEC3:
        return 3;
    case TG3_TYPE_VEC4:
    case TG3_TYPE_MAT2:
        return 4;
    case TG3_TYPE_MAT3:
        return 9;
    case TG3_TYPE_MAT4:
        return 16;
    default:
        break;
    }
    return 0;
}

float rawComp(const uint8_t* p, int ct) {
    switch (ct) {
    case TG3_COMPONENT_TYPE_BYTE:
        return (float)(int8_t)p[0];
    case TG3_COMPONENT_TYPE_UNSIGNED_BYTE:
        return (float)p[0];
    case TG3_COMPONENT_TYPE_SHORT:
        return (float)int16_t(uint16_t(p[0]) | uint16_t(p[1]) << 8);
    case TG3_COMPONENT_TYPE_UNSIGNED_SHORT:
        return (float)uint16_t(uint16_t(p[0]) | uint16_t(p[1]) << 8);
    case TG3_COMPONENT_TYPE_INT: {
        int32_t v;
        std::memcpy(&v, p, 4);
        return (float)v;
    }
    case TG3_COMPONENT_TYPE_UNSIGNED_INT: {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return (float)v;
    }
    case TG3_COMPONENT_TYPE_FLOAT: {
        float f;
        std::memcpy(&f, p, 4);
        return f;
    }
    case TG3_COMPONENT_TYPE_DOUBLE: {
        double d;
        std::memcpy(&d, p, 8);
        return (float)d;
    }
    default:
        break;
    }
    return 0.0f;
}

float normInt(const uint8_t* p, int ct) {
    switch (ct) {
    case TG3_COMPONENT_TYPE_BYTE:
        return ((int8_t)p[0] + 128) / 128.0f; // NOLINT(bugprone-narrowing-conversions): small ints, exact in float
    case TG3_COMPONENT_TYPE_UNSIGNED_BYTE:
        return p[0] / 255.0f; // NOLINT(bugprone-narrowing-conversions): small ints, exact in float
    case TG3_COMPONENT_TYPE_SHORT:
        return (int16_t(uint16_t(p[0]) | uint16_t(p[1]) << 8) + 32768) /
               32768.0f; // NOLINT(bugprone-narrowing-conversions): small ints, exact in float
    case TG3_COMPONENT_TYPE_UNSIGNED_SHORT:
        return uint16_t(uint16_t(p[0]) | uint16_t(p[1]) << 8) /
               65535.0f; // NOLINT(bugprone-narrowing-conversions): small ints, exact in float
    default:
        break;
    }
    return 0.0f;
}

bool readAccessor(const tg3_model& m, int32_t accIdx, int wantComps, std::vector<float>& out) {
    if (accIdx < 0 || (uint32_t)accIdx >= m.accessors_count)
        return false;
    const tg3_accessor& a = m.accessors[accIdx];
    const int comps = typeComps(a.type);
    if (comps != wantComps || a.sparse.is_sparse)
        return false;
    if (a.buffer_view < 0) {
        out.assign((size_t)a.count * comps, 0.0f);
        return true;
    }
    if ((uint32_t)a.buffer_view >= m.buffer_views_count ||
        (uint32_t)m.buffer_views[a.buffer_view].buffer >= m.buffers_count)
        return false;
    const tg3_buffer_view& bv = m.buffer_views[a.buffer_view];
    const tg3_buffer& buf = m.buffers[bv.buffer];
    const int cs = compSize(a.component_type);
    if (cs == 0)
        return false;
    const uint64_t elem = (uint64_t)cs * comps;
    const uint64_t stride = bv.byte_stride ? bv.byte_stride : elem;
    if (bv.byte_offset + a.byte_offset + stride * a.count > buf.data.count)
        return false;
    const uint8_t* base = buf.data.data + bv.byte_offset + a.byte_offset;
    out.resize((size_t)a.count * comps);
    if (a.normalized && cs < 4) {
        for (uint64_t i = 0; i < a.count; ++i)
            for (int c = 0; c < comps; ++c)
                out[i * comps + c] = normInt(base + (size_t)stride * i + (size_t)c * cs, a.component_type);
        return true;
    }
    for (uint64_t i = 0; i < a.count; ++i)
        for (int c = 0; c < comps; ++c)
            out[i * comps + c] = rawComp(base + (size_t)stride * i + (size_t)c * cs, a.component_type);
    return true;
}

int32_t attrAccessor(const tg3_primitive& p, const char* name) {
    for (uint32_t i = 0; i < p.attributes_count; ++i)
        if (s(p.attributes[i].key) == name)
            return p.attributes[i].value;
    return -1;
}

void computeNormals(const std::vector<float>& pos, const std::vector<uint32_t>& idx, std::vector<float>& nrm) {
    nrm.assign(pos.size(), 0.0f);
    for (size_t i = 0; i + 2 < idx.size(); i += 3) {
        const V3 a{pos[(size_t)idx[i] * 3], pos[(size_t)idx[i] * 3 + 1], pos[(size_t)idx[i] * 3 + 2]};
        const V3 b{pos[(size_t)idx[i + 1] * 3], pos[(size_t)idx[i + 1] * 3 + 1], pos[(size_t)idx[i + 1] * 3 + 2]};
        const V3 c{pos[(size_t)idx[i + 2] * 3], pos[(size_t)idx[i + 2] * 3 + 1], pos[(size_t)idx[i + 2] * 3 + 2]};
        const V3 n = glm::cross(b - a, c - a);
        for (int j = 0; j < 3; ++j) {
            const size_t v = (size_t)idx[i + j] * 3;
            nrm[v] += n.x;
            nrm[v + 1] += n.y;
            nrm[v + 2] += n.z;
        }
    }
    for (size_t i = 0; i < nrm.size(); i += 3) {
        V3 n{nrm[i], nrm[i + 1], nrm[i + 2]};
        if (glm::length(n) < 1e-12f)
            n = {0, 0, 1};
        n = glm::normalize(n);
        nrm[i] = n.x;
        nrm[i + 1] = n.y;
        nrm[i + 2] = n.z;
    }
}

bool packPrimitive(const tg3_model& m, const tg3_mesh& gm, const tg3_primitive& p, Mesh& out, std::string& warn) {
    if (p.mode != -1 && p.mode != 4) {
        warn = "primitive mode is not triangles";
        return false;
    }
    std::vector<float> pos, nrm, uv, idxf;
    if (!readAccessor(m, attrAccessor(p, "POSITION"), 3, pos)) {
        warn = "missing or invalid POSITION";
        return false;
    }
    readAccessor(m, attrAccessor(p, "NORMAL"), 3, nrm);
    if (!readAccessor(m, attrAccessor(p, "TEXCOORD_0"), 2, uv))
        uv.assign(pos.size() / 3 * 2, 0.0f);
    const uint64_t n = pos.size() / 3;
    if (p.indices >= 0) {
        if (!readAccessor(m, p.indices, 1, idxf)) {
            warn = "missing or invalid indices";
            return false;
        }
        for (float v : idxf)
            if (v < 0.0f || v >= (float)n) {
                warn = "index out of range";
                return false;
            }
    } else {
        for (uint64_t i = 0; i < n; ++i)
            idxf.push_back((float)i);
    }
    bool baked = false, skipped = false;
    for (uint32_t t = 0; t < p.targets_count; ++t) {
        const float w = t < gm.weights_count ? (float)gm.weights[t] : 0.0f;
        if (std::fabs(w) < 1e-6f)
            continue;
        int32_t acc = -1;
        for (uint32_t i = 0; i < p.target_attribute_counts[t]; ++i)
            if (s(p.targets[t][i].key) == "POSITION")
                acc = p.targets[t][i].value;
        std::vector<float> d;
        if (acc < 0 || !readAccessor(m, acc, 3, d) || d.size() != pos.size()) {
            skipped = true;
            continue;
        }
        for (size_t i = 0; i < pos.size(); ++i)
            pos[i] += w * d[i];
        baked = true;
    }
    if (skipped)
        warn = "some morph targets have no POSITION delta (only POSITION is applied); skipped";
    if (nrm.empty() || baked) {
        std::vector<uint32_t> idx(idxf.begin(), idxf.end());
        computeNormals(pos, idx, nrm);
    }
    out.pos = std::move(pos);
    out.nrm = std::move(nrm);
    out.uv = std::move(uv);
    for (float v : idxf)
        out.indices.push_back((uint32_t)v);
    return true;
}

Quat mat3ToQuat(const V3& r0, const V3& r1, const V3& r2) {
    const float m00 = r0.x, m01 = r0.y, m02 = r0.z;
    const float m10 = r1.x, m11 = r1.y, m12 = r1.z;
    const float m20 = r2.x, m21 = r2.y, m22 = r2.z;
    const float tr = m00 + m11 + m22;
    Quat q;
    if (tr > 0.0f) {
        const float s = 0.5f / std::sqrt(tr + 1.0f);
        q = Quat{0.25f / s, (m21 - m12) * s, (m02 - m20) * s, (m10 - m01) * s};
    } else if (m00 > m11 && m00 > m22) {
        const float s = 2.0f * std::sqrt(1.0f + m00 - m11 - m22);
        q = Quat{(m21 - m12) / s, 0.25f * s, (m01 + m10) / s, (m02 + m20) / s};
    } else if (m11 > m22) {
        const float s = 2.0f * std::sqrt(1.0f + m11 - m00 - m22);
        q = Quat{(m02 - m20) / s, (m01 + m10) / s, 0.25f * s, (m12 + m21) / s};
    } else {
        const float s = 2.0f * std::sqrt(1.0f + m22 - m00 - m11);
        q = Quat{(m10 - m01) / s, (m02 + m20) / s, (m12 + m21) / s, 0.25f * s};
    }
    const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return Quat{q.w / l, q.x / l, q.y / l, q.z / l};
}

bool nodePose(const tg3_node& n, Transform& out) {
    if (!n.has_matrix) {
        out = {{(float)n.translation[0], (float)n.translation[1], (float)n.translation[2]},
               Quat((float)n.rotation[3], (float)n.rotation[0], (float)n.rotation[1], (float)n.rotation[2]),
               {(float)n.scale[0], (float)n.scale[1], (float)n.scale[2]}};
        return out.scale.x >= 1e-9f && out.scale.y >= 1e-9f && out.scale.z >= 1e-9f;
    }
    const double* M = n.matrix;
    out.pos = {(float)M[12], (float)M[13], (float)M[14]};
    V3 c0{(float)M[0], (float)M[1], (float)M[2]};
    V3 c1{(float)M[4], (float)M[5], (float)M[6]};
    V3 c2{(float)M[8], (float)M[9], (float)M[10]};
    out.scale = {glm::length(c0), glm::length(c1), glm::length(c2)};
    if (out.scale.x < 1e-9f || out.scale.y < 1e-9f || out.scale.z < 1e-9f)
        return false;
    c0 /= out.scale.x;
    c1 /= out.scale.y;
    c2 /= out.scale.z;
    if (glm::dot(glm::cross(c0, c1), c2) < 0.0f) {
        c2 = -c2;
        out.scale.z = -out.scale.z;
    }
    c2 = glm::normalize(c2 - c1 * glm::dot(c2, c1));
    c1 = glm::normalize(c1 - c0 * glm::dot(c1, c0));
    out.quat = mat3ToQuat({c0.x, c1.x, c2.x}, {c0.y, c1.y, c2.y}, {c0.z, c1.z, c2.z});
    return true;
}

struct GltfCtx {
    entt::registry& reg;
    const tg3_model* m;
    std::string fileBase;
    std::string fileId;
    std::string baseDir;
    entt::entity root;
    std::vector<entt::entity> materials;
    std::map<std::pair<int32_t, bool>, entt::entity> textures;
    struct PendingPrim {
        int32_t nodeIdx, meshIdx, primIdx;
    };
    std::vector<entt::entity> nodeEntities;
    std::vector<entt::entity> skinChars;
    std::vector<PendingPrim> pending;
    std::vector<std::string> usedNames;
    std::string namePrefix;
};

void gltfWarn(const std::string& fileBase, const std::string& msg) {
    std::fprintf(stderr, "3dsim: gltf %s: %s\n", fileBase.c_str(), msg.c_str());
}

std::string imageId(const tg3_model* m, const std::string& baseDir, const std::string& fileId, int32_t imgIdx) {
    const tg3_image& img = m->images[imgIdx];
    if (img.uri.data && img.buffer_view < 0 && strncmp(img.uri.data, "data:", 5) != 0)
        return baseDir + "/" + s(img.uri);
    return fileId + "#img" + std::to_string(imgIdx);
}

entt::entity textureForImage(GltfCtx& c, int32_t imgIdx, bool srgb) {
    if (imgIdx < 0 || (uint32_t)imgIdx >= c.m->images_count)
        return entt::null;
    const auto key = std::make_pair(imgIdx, srgb);
    const auto it = c.textures.find(key);
    if (it != c.textures.end() && it->second != entt::null)
        return it->second;
    std::vector<uint8_t> px;
    int wpx = 0, hpx = 0;
    if (!decodeImage(*c.m, imgIdx, c.baseDir, px, wpx, hpx, srgb)) {
        gltfWarn(c.fileBase, "cannot decode image " + std::to_string(imgIdx));
        return entt::null;
    }
    return c.textures[key] = makeTexture(c.reg, imageId(c.m, c.baseDir, c.fileId, imgIdx), px.data(), wpx, hpx);
}

entt::entity textureForTexture(GltfCtx& c, int32_t texIdx, bool srgb) {
    if (texIdx < 0 || (uint32_t)texIdx >= c.m->textures_count)
        return entt::null;
    return textureForImage(c, c.m->textures[texIdx].source, srgb);
}

// KHR_texture_transform hangs off a textureInfo (not the material), and tg3 keeps unknown ones as generic
// extension objects. glTF defines the mapping as uv' = offset + rotate(uv / scale).
bool readUvTransform(const tg3_extras_ext& ext, float* uvOffset, float* uvScale, float* uvRotation,
                     const std::string& fileBase) {
    for (uint32_t i = 0; i < ext.extensions_count; ++i) {
        if (s(ext.extensions[i].name) != "KHR_texture_transform")
            continue;
        const tg3_value& xv = ext.extensions[i].value;
        for (uint32_t j = 0; j < xv.object_count; ++j) {
            const auto& od = xv.object_data[j];
            const std::string k = s(od.key);
            if ((k == "offset" || k == "scale") && od.value.type == TG3_VALUE_ARRAY && od.value.array_count == 2) {
                float* dst = k == "offset" ? uvOffset : uvScale;
                for (uint32_t n = 0; n < 2; ++n)
                    if (od.value.array_data[n].type == TG3_VALUE_REAL)
                        dst[n] = (float)od.value.array_data[n].real_val;
            } else if (k == "rotation" && od.value.type == TG3_VALUE_REAL) {
                *uvRotation = (float)od.value.real_val;
            } else if (k == "texCoord" && od.value.type == TG3_VALUE_INT && od.value.int_val > 0) {
                gltfWarn(fileBase, "KHR_texture_transform texCoord " + std::to_string(od.value.int_val) +
                                       " ignored: TEXCOORD_0 is the only set this renderer samples");
            }
        }
        return true;
    }
    return false;
}

struct MatVals {
    V3 baseColor = {1, 1, 1}, emissive = {0, 0, 0};
    float metallic = 0.0f, roughness = 1.0f, alpha = 1.0f, alphaCutoff = 0.5f;
    int alphaMode = 0;
    float normalScale = 1.0f;
    bool hasNormal = false;
    float refraction = 0.0f, ior = 0.0f;
    V3 ssssWeight = {0, 0, 0};
    bool hasSsss = false;
    float uvOffset[2] = {0.0f, 0.0f}, uvScale[2] = {1.0f, 1.0f};
    float uvRotation = 0.0f;
    struct Slot {
        const char* field;
        int32_t idx, coord;
        bool srgb;
    };
    std::array<Slot, 5> slots;
};

MatVals matVals(const tg3_material& gm, const std::string& fileBase) {
    MatVals v;
    const auto& pbr = gm.pbr_metallic_roughness;
    v.baseColor = {srgbToLinear((float)pbr.base_color_factor[0]), srgbToLinear((float)pbr.base_color_factor[1]),
                   srgbToLinear((float)pbr.base_color_factor[2])};
    v.emissive = {srgbToLinear((float)gm.emissive_factor[0]), srgbToLinear((float)gm.emissive_factor[1]),
                  srgbToLinear((float)gm.emissive_factor[2])};
    v.metallic = (float)pbr.metallic_factor;
    v.roughness = (float)pbr.roughness_factor;
    v.slots[0] = {"tex", pbr.base_color_texture.index, pbr.base_color_texture.tex_coord, true};
    v.slots[1] = {"texMR", pbr.metallic_roughness_texture.index, pbr.metallic_roughness_texture.tex_coord, false};
    v.slots[2] = {"texNormal", gm.normal_texture.index, gm.normal_texture.tex_coord, false};
    v.slots[3] = {"texEmissive", gm.emissive_texture.index, gm.emissive_texture.tex_coord, true};
    v.slots[4] = {"texTransmission", -1, 0, false}; // weight map: linear data, filled by the extension below
    // one transform per material: the baseColor slot's if it has one, otherwise the first slot that does
    const std::array<const tg3_extras_ext*, 4> uvHosts = {&pbr.base_color_texture.ext,
                                                          &pbr.metallic_roughness_texture.ext,
                                                          &gm.normal_texture.ext, &gm.emissive_texture.ext};
    for (const tg3_extras_ext* h : uvHosts)
        if (readUvTransform(*h, v.uvOffset, v.uvScale, &v.uvRotation, fileBase))
            break;
    v.hasNormal = gm.normal_texture.index >= 0;
    if (v.hasNormal)
        v.normalScale = (float)gm.normal_texture.scale;
    v.alpha = (float)pbr.base_color_factor[3];
    v.alphaCutoff = (float)gm.alpha_cutoff;
    const std::string am = s(gm.alpha_mode);
    int mode = 0;
    if (am == "BLEND")
        mode = 2;
    else if (am == "MASK")
        mode = 1;
    v.alphaMode = mode;
    for (uint32_t i = 0; i < gm.ext.extensions_count; ++i) {
        if (s(gm.ext.extensions[i].name) != "KHR_materials_transmission")
            continue;
        const tg3_value& ext = gm.ext.extensions[i].value;
        double tf = 1.0;
        for (uint32_t j = 0; j < ext.object_count; ++j) {
            const auto& od = ext.object_data[j];
            if (s(od.key) == "transmissionFactor" && od.value.type == TG3_VALUE_REAL)
                tf = od.value.real_val;
            if (s(od.key) == "transmissionTexture") {
                // tg3 delivers texture-info as a nested object ({index, texCoord}); some files flatten to int
                const tg3_value& tv = od.value;
                int32_t ti = -1;
                if (tv.type == TG3_VALUE_INT)
                    ti = tv.int_val;
                else if (tv.type == TG3_VALUE_OBJECT)
                    for (uint32_t k = 0; k < tv.object_count; ++k)
                        if (s(tv.object_data[k].key) == "index" && tv.object_data[k].value.type == TG3_VALUE_INT)
                            ti = tv.object_data[k].value.int_val;
                if (ti >= 0)
                    v.slots[4] = {"texTransmission", ti, 0, false};
            }
        }
        if (tf > 0.0)
            v.refraction = (float)tf;
        break;
    }
    for (uint32_t i = 0; i < gm.ext.extensions_count; ++i) {
        if (s(gm.ext.extensions[i].name) != "KHR_materials_ior")
            continue;
        const tg3_value& ext = gm.ext.extensions[i].value;
        double io = 1.5;
        for (uint32_t j = 0; j < ext.object_count; ++j) {
            const auto& od = ext.object_data[j];
            if (s(od.key) == "ior" && od.value.type == TG3_VALUE_REAL)
                io = od.value.real_val;
            if (s(od.key) == "iorTexture" && od.value.type == TG3_VALUE_INT && od.value.int_val >= 0)
                gltfWarn(fileBase, "iorTexture is not supported (ignored; use ior)");
        }
        v.ior = (float)io;
        break;
    }
    for (uint32_t i = 0; i < gm.ext.extensions_count; ++i) {
        if (s(gm.ext.extensions[i].name) != "KHR_materials_volume")
            continue;
        const tg3_value& ext = gm.ext.extensions[i].value;
        float bt[3] = {0.0f, 0.0f, 0.0f};
        bool haveBt = false, warnedAttenuation = false;
        for (uint32_t j = 0; j < ext.object_count; ++j) {
            const auto& od = ext.object_data[j];
            const std::string k = s(od.key);
            if (k == "baseColorTransmission" && od.value.type == TG3_VALUE_ARRAY && od.value.array_count == 3) {
                for (uint32_t n = 0; n < 3; ++n)
                    if (od.value.array_data[n].type == TG3_VALUE_REAL)
                        bt[n] = (float)od.value.array_data[n].real_val;
                haveBt = true;
            }
            if ((k == "baseColorTransmissionTexture" || k == "thicknessTexture") && od.value.type == TG3_VALUE_INT &&
                od.value.int_val >= 0)
                gltfWarn(fileBase, k + " is not supported (ignored)");
            if ((k == "attenuationColor" || k == "attenuationColorExtinction" || k == "attenuationDistance" ||
                 k == "thickness") &&
                !warnedAttenuation) {
                gltfWarn(fileBase, "KHR_materials_volume attenuation/thickness are not supported (ignored; volume maps "
                                   "to ssssWeight only)");
                warnedAttenuation = true;
            }
        }
        if (haveBt) {
            v.ssssWeight = V3{bt[0], bt[1], bt[2]};
            v.hasSsss = true;
        }
        break;
    }
    return v;
}

template <typename Cb> void applyMatSlots(const MatVals& v, const std::string& fileBase, Cb&& cb) {
    for (const auto& t : v.slots) {
        if (t.idx < 0)
            continue;
        if (t.coord != 0) {
            gltfWarn(fileBase, std::string(t.field) + " uses uv channel " + std::to_string(t.coord) +
                                   " (only uv0 is packed); map skipped");
            continue;
        }
        cb(t.field, t.idx, t.srgb);
    }
}

entt::entity materialFor(GltfCtx& c, int32_t matIdx) {
    if (matIdx >= 0 && (uint32_t)matIdx < c.materials.size() && c.materials[matIdx] != entt::null)
        return c.materials[matIdx];
    if (matIdx < 0 || (uint32_t)matIdx >= c.m->materials_count)
        return spawnMaterial(c.reg, V3{1, 1, 1}, 0.0f, 1.0f, V3{0, 0, 0}, nullptr);
    const tg3_material& gm = c.m->materials[matIdx];
    const std::string name = gm.name.data ? s(gm.name) : "mat_" + std::to_string(matIdx);
    std::string full = c.fileBase + "/" + name;
    for (int n = 1; std::ranges::find(c.usedNames, full) != c.usedNames.end(); ++n)
        full = c.fileBase + "/" + name + "." + std::to_string(n);
    c.usedNames.push_back(full);
    const MatVals v = matVals(gm, c.fileBase);
    const entt::entity e = spawnMaterial(c.reg, v.baseColor, v.metallic, v.roughness, v.emissive, full.c_str());
    auto& mat = c.reg.get<Material>(e);
    applyMatSlots(v, c.fileBase, [&](const char* f, int32_t i, bool srgb) {
        entt::entity* p; // f is a null-terminated slot name
        if (f == "tex")
            p = &mat.tex; // NOLINT(clang-diagnostic-string-compare)
        else if (f == "texMR")
            p = &mat.texMR; // NOLINT(clang-diagnostic-string-compare)
        else if (f == "texNormal")
            p = &mat.texNormal; // NOLINT(clang-diagnostic-string-compare)
        else if (f == "texTransmission")
            p = &mat.texTransmission; // NOLINT(clang-diagnostic-string-compare)
        else
            p = &mat.texEmissive;
        *p = textureForTexture(c, i, srgb);
    });
    mat.alpha = v.alpha;
    mat.alphaCutoff = v.alphaCutoff;
    mat.alphaMode = v.alphaMode;
    if (v.hasNormal)
        mat.normalScale = v.normalScale;
    if (v.refraction > 0.0f)
        mat.refraction = v.refraction;
    if (v.ior > 0.0f)
        mat.ior = v.ior;
    mat.uvOffset = V2{v.uvOffset[0], v.uvOffset[1]};
    mat.uvScale = V2{v.uvScale[0], v.uvScale[1]};
    mat.uvRotation = v.uvRotation;
    if (v.hasSsss)
        mat.ssssWeight = v.ssssWeight;
    return c.materials[matIdx] = e;
}

int32_t skinOf(const GltfCtx& c, int32_t nodeIdx) {
    const int32_t s = c.m->nodes[nodeIdx].skin;
    if (s >= 0)
        return s;
    return c.m->skins_count == 1 ? 0 : -1;
}

int32_t jointAcc(const tg3_primitive& p) {
    const int32_t a = attrAccessor(p, "JOINTS_0");
    return a >= 0 ? a : attrAccessor(p, "JOINT_0");
}

std::vector<std::string> targetNames(const tg3_mesh& gm) {
    std::vector<std::string> out;
    if (!gm.ext.extras || gm.ext.extras->type != TG3_VALUE_OBJECT)
        return out;
    const tg3_value& ex = *gm.ext.extras;
    for (uint32_t i = 0; i < ex.object_count; ++i) {
        if (s(ex.object_data[i].key) != "targetNames")
            continue;
        const tg3_value& arr = ex.object_data[i].value;
        if (arr.type != TG3_VALUE_ARRAY)
            break;
        for (uint32_t j = 0; j < arr.array_count; ++j)
            if (arr.array_data[j].type == TG3_VALUE_STRING)
                out.push_back(s(arr.array_data[j].string_val));
        break;
    }
    return out;
}

void finishSkinned(GltfCtx& c) {
    for (const auto& pp : c.pending) {
        const int32_t skin = skinOf(c, pp.nodeIdx);
        const tg3_mesh& gm = c.m->meshes[pp.meshIdx];
        const tg3_primitive& p = gm.primitives[pp.primIdx];
        if (p.mode != -1 && p.mode != 4) {
            gltfWarn(c.fileBase, "skinned prim: primitive mode is not triangles");
            continue;
        }
        if (c.skinChars[skin] == entt::null) {
            const tg3_skin& sk = c.m->skins[skin];
            const std::string skelName = c.namePrefix + s(sk.name);
            std::vector<entt::entity> jointEntities;
            jointEntities.resize(sk.joints_count);
            for (uint32_t i = 0; i < sk.joints_count; ++i) {
                const int32_t ji = sk.joints[i];
                jointEntities[i] = (uint32_t)ji < c.m->nodes_count ? c.nodeEntities[ji] : entt::null;
            }
            std::vector<float> ibf;
            const bool haveIbm = sk.inverse_bind_matrices >= 0 &&
                                 readAccessor(*c.m, sk.inverse_bind_matrices, 16, ibf) &&
                                 ibf.size() == (size_t)16 * sk.joints_count;
            if (!haveIbm)
                gltfWarn(c.fileBase,
                         "skin " + std::to_string(skin) + ": missing or bad inverseBindMatrices (identity)");
            std::vector<Mat4> invBinds;
            for (uint32_t i = 0; i < sk.joints_count; ++i) {
                Mat4 m(1.0f);
                if (haveIbm)
                    std::memcpy(&m, ibf.data() + (size_t)16 * i, 64);
                invBinds.push_back(m);
            }
            for (uint32_t i = 0; i < sk.joints_count; ++i) {
                const int32_t ji = sk.joints[i];
                if ((uint32_t)ji >= c.m->nodes_count)
                    continue;
                const tg3_node& jn = c.m->nodes[ji];
                if (!jn.has_matrix &&
                    (std::fabs(jn.scale[0] - jn.scale[1]) > 1e-4 || std::fabs(jn.scale[1] - jn.scale[2]) > 1e-4)) {
                    gltfWarn(c.fileBase,
                             "joint " + s(jn.name) + " has non-uniform scale (approximated by the DQ scale blend)");
                    break;
                }
            }
            Skeleton skelComp;
            skelComp.name = skelName;
            for (uint32_t i = 0; i < sk.joints_count; ++i)
                skelComp.boneNames.push_back(
                    (uint32_t)sk.joints[i] < c.m->nodes_count ? s(c.m->nodes[sk.joints[i]].name) : "");
            skelComp.joints = std::move(jointEntities);
            skelComp.invBinds = std::move(invBinds);
            skelComp.placement = c.nodeEntities[pp.nodeIdx];
            const entt::entity skelEnt = c.reg.create();
            setName(c.reg, skelEnt, skelName);
            c.reg.emplace<Skeleton>(skelEnt, std::move(skelComp));
            c.reg.emplace<Parent>(skelEnt, c.root);
            c.skinChars[skin] = skelEnt;
        }
        const entt::entity skelEnt = c.skinChars[skin];
        if (skelEnt == entt::null)
            continue;
        const int nJ = (int)c.m->skins[skin].joints_count;

        std::vector<float> pos0;
        if (!readAccessor(*c.m, attrAccessor(p, "POSITION"), 3, pos0) || pos0.empty()) {
            gltfWarn(c.fileBase, "skinned prim: bad POSITION");
            continue;
        }
        const int nV = (int)(pos0.size() / 3);
        Mesh pm;
        pm.pos = std::move(pos0);
        std::vector<float> nrm0;
        if (readAccessor(*c.m, attrAccessor(p, "NORMAL"), 3, nrm0) && nrm0.size() == (size_t)nV * 3) {
            pm.nrm = std::move(nrm0);
        } else {
            std::vector<uint32_t> idx;
            std::vector<float> idxf;
            if (p.indices >= 0 && readAccessor(*c.m, p.indices, 1, idxf))
                for (float v : idxf)
                    idx.push_back((uint32_t)v);
            computeNormals(pm.pos, idx, pm.nrm);
        }
        const int32_t ja = jointAcc(p);
        const int32_t wa =
            attrAccessor(p, "WEIGHTS_0") >= 0 ? attrAccessor(p, "WEIGHTS_0") : attrAccessor(p, "WEIGHT_0");
        std::vector<float> jf, wf;
        if (!readAccessor(*c.m, ja, 4, jf) || jf.size() != (size_t)4 * nV) {
            gltfWarn(c.fileBase, "skinned prim: bad JOINTS_0");
            continue;
        }
        const int wc = wa >= 0 ? typeComps(c.m->accessors[wa].type) : 0;
        const bool haveW = wc > 0 && readAccessor(*c.m, wa, wc, wf) && wf.size() == (size_t)wc * nV;
        if (wc > 0 && !haveW)
            gltfWarn(c.fileBase, "skinned prim: bad WEIGHTS_0 (treating as zero)");
        pm.joints.resize((size_t)4 * nV);
        pm.weights.assign((size_t)4 * nV, 0.0f);
        bool badJoint = false;
        for (int v = 0; v < nV; ++v) {
            float sum = 0.0f;
            for (int i = 0; i < 4; ++i) {
                const float jv = jf[4 * v + i];
                const bool okJ = jv >= 0.0f && jv < (float)nJ;
                if (!okJ)
                    badJoint = true;
                pm.joints[4 * v + i] = okJ ? (uint32_t)jv : 0;
                const float wgt = (i < wc && haveW) ? wf[wc * v + i] : 0.0f;
                pm.weights[4 * v + i] = wgt;
                sum += wgt;
            }
            if (sum > 1e-6f)
                for (int i = 0; i < 4; ++i)
                    pm.weights[4 * v + i] /= sum;
        }
        if (badJoint)
            gltfWarn(c.fileBase, "skinned prim: joint index out of range (clamped)");
        std::vector<float> uv, idxf;
        if (!readAccessor(*c.m, attrAccessor(p, "TEXCOORD_0"), 2, uv) || uv.size() != (size_t)nV * 2)
            uv.assign((size_t)nV * 2, 0.0f);
        pm.uv = std::move(uv);
        bool badIdx = false;
        if (p.indices >= 0) {
            if (!readAccessor(*c.m, p.indices, 1, idxf))
                badIdx = true;
            for (float v : idxf) {
                if (v < 0.0f || v >= (float)nV) {
                    badIdx = true;
                    break;
                }
                pm.indices.push_back((uint32_t)v);
            }
        } else {
            for (int i = 0; i < nV; ++i)
                pm.indices.push_back((uint32_t)i);
        }
        if (badIdx) {
            gltfWarn(c.fileBase, "skinned prim: index out of range");
            continue;
        }
        const std::string mName = s(gm.name);
        std::string cname = mName.empty() ? "prim" : mName;
        if (!mName.empty() && gm.primitives_count > 1) {
            cname += "_";
            cname += std::to_string(pp.primIdx);
        }
        const std::vector<std::string> names = targetNames(gm);
        for (int t = 0; t < (int)p.targets_count; ++t) {
            SubMesh sh;
            sh.name = t < (int)names.size() && !names[t].empty() ? names[t] : "target" + std::to_string(t);
            if (t < (int)gm.weights_count)
                sh.weight = (float)gm.weights[t];
            int32_t acc = -1;
            bool hasNrm = false;
            for (uint32_t i = 0; i < p.target_attribute_counts[t]; ++i) {
                const std::string k = s(p.targets[t][i].key);
                if (k == "POSITION")
                    acc = p.targets[t][i].value;
                else if (k == "NORMAL")
                    hasNrm = true;
            }
            if (acc >= 0) {
                std::vector<float> d;
                if (readAccessor(*c.m, acc, 3, d) && d.size() == (size_t)nV * 3)
                    sh.pos = std::move(d);
                else
                    gltfWarn(c.fileBase, "skinned prim " + cname + ": target " + std::to_string(t) +
                                             " POSITION delta mismatch (slot zeroed)");
            } else if (hasNrm) {
                gltfWarn(c.fileBase, "skinned prim " + cname + ": target " + std::to_string(t) +
                                         " has no POSITION delta (slot zeroed)");
            }
            pm.shapes.push_back(std::move(sh));
        }
        const entt::entity child = c.reg.create();
        setName(c.reg, child, cname);
        c.reg.emplace<Geometry>(child, Geometry{std::move(pm)});
        addMesh(c.reg, child, child, materialFor(c, p.material), c.nodeEntities[pp.nodeIdx]);
        c.reg.get<Skeleton>(skelEnt).meshes.push_back(child);
    }
}

entt::entity buildNode(GltfCtx& c, int32_t nodeIdx, entt::entity parent) {
    if (nodeIdx < 0 || (uint32_t)nodeIdx >= c.m->nodes_count)
        return entt::null;
    const tg3_node& n = c.m->nodes[nodeIdx];
    Transform t{};
    if (!nodePose(n, t)) {
        gltfWarn(c.fileBase, "node " + s(n.name) + ": degenerate transform");
        return entt::null;
    }
    entt::entity e = c.reg.create();
    const std::string name = s(n.name).empty() ? "node" + std::to_string(nodeIdx) : s(n.name);
    setName(c.reg, e, c.namePrefix + name);
    c.reg.emplace<Transform>(e, t);
    c.nodeEntities[nodeIdx] = e;
    if (parent != entt::null)
        c.reg.emplace<Parent>(e, parent);
    if (n.mesh >= 0 && (uint32_t)n.mesh < c.m->meshes_count) {
        const tg3_mesh& gm = c.m->meshes[n.mesh];
        const std::string mName = s(gm.name);
        const int32_t skin = skinOf(c, nodeIdx);
        for (uint32_t i = 0; i < gm.primitives_count; ++i) {
            const tg3_primitive& p = gm.primitives[i];
            if (skin >= 0 && jointAcc(p) >= 0) {
                c.pending.push_back({nodeIdx, n.mesh, (int32_t)i});
                continue;
            }
            if (jointAcc(p) >= 0) {
                std::string wmsg = "skinned mesh ";
                wmsg += mName;
                wmsg += ": no usable skin, using bind pose";
                gltfWarn(c.fileBase, wmsg);
            }
            Mesh pm;
            std::string pwarn;
            const bool ok = packPrimitive(*c.m, gm, p, pm, pwarn);
            if (!pwarn.empty()) {
                std::string wmsg = "mesh ";
                wmsg += mName;
                wmsg += " primitive ";
                wmsg += std::to_string(i);
                wmsg += ": ";
                wmsg += pwarn;
                gltfWarn(c.fileBase, wmsg);
            }
            if (!ok || pm.vertexCount() == 0)
                continue;
            const entt::entity child = c.reg.create();
            std::string cname = mName.empty() ? "prim" : mName;
            if (!mName.empty() && gm.primitives_count > 1) {
                cname += "_";
                cname += std::to_string(i);
            }
            setName(c.reg, child, cname);
            entt::entity geomEnt = c.reg.create();
            c.reg.emplace<Geometry>(geomEnt, Geometry{pm});
            addMesh(c.reg, child, geomEnt, materialFor(c, p.material), e);
        }
    }
    for (uint32_t i = 0; i < n.children_count; ++i)
        buildNode(c, n.children[i], e);
    return e;
}

struct GltfTblCtx {
    const tg3_model* m;
    std::string fileBase;
    std::string fileId;
    std::string baseDir;
    std::map<int32_t, std::string> matKeys;
    std::map<std::pair<int32_t, bool>, std::string> texKeys;
    std::set<std::string> usedNames;
    std::map<int32_t, std::string> nodeKeys;
    std::map<int32_t, std::vector<std::string>> skinMeshes;
    std::map<int32_t, std::string> skinPlacement;
    std::string ns;
};

CompField fNum(const std::string& name, float v) {
    CompField f;
    f.name = name;
    f.v[0] = v;
    f.n = 1;
    return f;
}

CompField fVec(const std::string& name, const float* v, int n) {
    CompField f;
    f.name = name;
    for (int i = 0; i < n && i < 4; ++i)
        f.v[i] = v[i];
    f.n = n;
    return f;
}

CompField fArr(const std::string& name, const std::vector<float>& a) {
    CompField f;
    f.name = name;
    f.isArr = true;
    f.arr = a;
    f.n = (int)a.size();
    return f;
}

CompField fStr(const std::string& name, const std::string& sv) {
    CompField f;
    f.name = name;
    f.isStr = true;
    f.str = sv;
    return f;
}

CompField fStrArr(const std::string& name, const std::vector<std::string>& a) {
    CompField f;
    f.name = name;
    f.isStrArr = true;
    f.strArr = a;
    f.n = (int)a.size();
    return f;
}

std::string uniqueNameT(GltfTblCtx& c, const std::string& base) {
    const std::string prefixed = c.ns.empty() ? base : c.ns + "/" + base;
    std::string n = prefixed;
    for (int i = 2; std::ranges::find(c.usedNames, n) != c.usedNames.end(); ++i)
        n = prefixed + "#" + std::to_string(i);
    c.usedNames.insert(n);
    return n;
}

std::string texKeyForImage(GltfTblCtx& c, int32_t imgIdx, bool srgb, GltfTableData& out) {
    if (imgIdx < 0 || (uint32_t)imgIdx >= c.m->images_count)
        return "";
    const auto key = std::make_pair(imgIdx, srgb);
    const auto it = c.texKeys.find(key);
    if (it != c.texKeys.end())
        return it->second;
    std::vector<uint8_t> px;
    int wpx = 0, hpx = 0;
    if (!decodeImage(*c.m, imgIdx, c.baseDir, px, wpx, hpx, srgb)) {
        gltfWarn(c.fileBase, "cannot decode image " + std::to_string(imgIdx));
        return "";
    }
    const std::string k = uniqueNameT(c, "tex_" + std::to_string(imgIdx) + (srgb ? "_s" : ""));
    c.texKeys[key] = k;
    const std::string id = imageId(c.m, c.baseDir, c.fileId, imgIdx);
    registerEmbeddedTexture(id, px, (uint32_t)wpx, (uint32_t)hpx);
    CompFields tf;
    tf.push_back(fStr("path", id));
    tf.push_back(fStr("space", "linear"));
    out.nodes[k]["Texture"] = std::move(tf);
    out.keys.push_back(k);
    return k;
}

std::string texKeyForTexture(GltfTblCtx& c, int32_t texIdx, bool srgb, GltfTableData& out) {
    if (texIdx < 0 || (uint32_t)texIdx >= c.m->textures_count)
        return "";
    return texKeyForImage(c, c.m->textures[texIdx].source, srgb, out);
}

std::string matKeyFor(GltfTblCtx& c, int32_t matIdx, GltfTableData& out) {
    const auto it = c.matKeys.find(matIdx);
    if (it != c.matKeys.end())
        return it->second;
    std::string key;
    CompFields mf;
    if (matIdx < 0 || (uint32_t)matIdx >= c.m->materials_count) {
        key = uniqueNameT(c, "mat_default");
        const float bc[3] = {1.0f, 1.0f, 1.0f};
        const float em[3] = {0.0f, 0.0f, 0.0f};
        mf.push_back(fVec("baseColor", bc, 3));
        mf.push_back(fNum("metallic", 0.0f));
        mf.push_back(fNum("roughness", 1.0f));
        mf.push_back(fVec("emissive", em, 3));
    } else {
        const tg3_material& gm = c.m->materials[matIdx];
        key = uniqueNameT(c, s(gm.name).empty() ? "mat_" + std::to_string(matIdx) : s(gm.name));
        const MatVals v = matVals(gm, c.fileBase);
        mf.push_back(fVec("baseColor", &v.baseColor.x, 3));
        mf.push_back(fNum("metallic", v.metallic));
        mf.push_back(fNum("roughness", v.roughness));
        mf.push_back(fVec("emissive", &v.emissive.x, 3));
        applyMatSlots(v, c.fileBase, [&](const char* f, int32_t i, bool srgb) {
            const std::string tk = texKeyForTexture(c, i, srgb, out);
            if (!tk.empty())
                mf.push_back(fStr(f, tk));
        });
        if (v.hasNormal)
            mf.push_back(fNum("normalScale", v.normalScale));
        mf.push_back(fNum("alpha", v.alpha));
        mf.push_back(fNum("alphaCutoff", v.alphaCutoff));
        mf.push_back(fNum("alphaMode", (float)v.alphaMode));
        if (v.refraction > 0.0f)
            mf.push_back(fNum("refraction", v.refraction));
        if (v.ior > 0.0f)
            mf.push_back(fNum("ior", v.ior));
        if (v.hasSsss)
            mf.push_back(fVec("ssssWeight", &v.ssssWeight.x, 3));
        if (v.uvOffset[0] != 0.0f || v.uvOffset[1] != 0.0f)
            mf.push_back(fVec("uvOffset", v.uvOffset, 2));
        if (v.uvScale[0] != 1.0f || v.uvScale[1] != 1.0f)
            mf.push_back(fVec("uvScale", v.uvScale, 2));
        if (v.uvRotation != 0.0f)
            mf.push_back(fNum("uvRotation", v.uvRotation));
    }
    out.nodes[key]["Material"] = std::move(mf);
    out.keys.push_back(key);
    c.matKeys[matIdx] = key;
    return key;
}

bool readSkinnedMesh(const tg3_model& m, const tg3_mesh&, const tg3_primitive& p, int nJ, Mesh& out,
                     std::string& warn) {
    if (p.mode != -1 && p.mode != 4) {
        warn = "primitive mode is not triangles";
        return false;
    }
    std::vector<float> pos0;
    if (!readAccessor(m, attrAccessor(p, "POSITION"), 3, pos0) || pos0.empty()) {
        warn = "bad POSITION";
        return false;
    }
    const int nV = (int)(pos0.size() / 3);
    out.pos = std::move(pos0);
    std::vector<float> nrm0;
    if (readAccessor(m, attrAccessor(p, "NORMAL"), 3, nrm0) && nrm0.size() == (size_t)nV * 3) {
        out.nrm = std::move(nrm0);
    } else {
        std::vector<uint32_t> idx;
        std::vector<float> idxf;
        if (p.indices >= 0 && readAccessor(m, p.indices, 1, idxf))
            for (float v : idxf)
                idx.push_back((uint32_t)v);
        computeNormals(out.pos, idx, out.nrm);
    }
    const int32_t ja = jointAcc(p);
    const int32_t wa = attrAccessor(p, "WEIGHTS_0") >= 0 ? attrAccessor(p, "WEIGHTS_0") : attrAccessor(p, "WEIGHT_0");
    std::vector<float> jf, wf;
    if (!readAccessor(m, ja, 4, jf) || jf.size() != (size_t)4 * nV) {
        warn = "bad JOINTS_0";
        return false;
    }
    const int wc = wa >= 0 ? typeComps(m.accessors[wa].type) : 0;
    const bool haveW = wc > 0 && readAccessor(m, wa, wc, wf) && wf.size() == (size_t)wc * nV;
    if (wc > 0 && !haveW)
        warn = "bad WEIGHTS_0 (treating as zero)";
    out.joints.resize((size_t)4 * nV);
    out.weights.assign((size_t)4 * nV, 0.0f);
    bool badJoint = false;
    for (int v = 0; v < nV; ++v) {
        float sum = 0.0f;
        for (int i = 0; i < 4; ++i) {
            const float jv = jf[4 * v + i];
            const bool okJ = jv >= 0.0f && jv < (float)nJ;
            if (!okJ)
                badJoint = true;
            out.joints[4 * v + i] = okJ ? (uint32_t)jv : 0;
            const float wgt = (i < wc && haveW) ? wf[wc * v + i] : 0.0f;
            out.weights[4 * v + i] = wgt;
            sum += wgt;
        }
        if (sum > 1e-6f)
            for (int i = 0; i < 4; ++i)
                out.weights[4 * v + i] /= sum;
    }
    if (badJoint && warn.empty())
        warn = "joint index out of range (clamped)";
    std::vector<float> uv, idxf2;
    if (!readAccessor(m, attrAccessor(p, "TEXCOORD_0"), 2, uv) || uv.size() != (size_t)nV * 2)
        uv.assign((size_t)nV * 2, 0.0f);
    out.uv = std::move(uv);
    bool badIdx = false;
    if (p.indices >= 0) {
        if (!readAccessor(m, p.indices, 1, idxf2))
            badIdx = true;
        for (float v : idxf2) {
            if (v < 0.0f || v >= (float)nV) {
                badIdx = true;
                break;
            }
            out.indices.push_back((uint32_t)v);
        }
    } else {
        for (int i = 0; i < nV; ++i)
            out.indices.push_back((uint32_t)i);
    }
    if (badIdx) {
        warn = "index out of range";
        return false;
    }
    return true;
}

void nodeToTable(GltfTblCtx& c, int32_t nodeIdx, const std::string& parentKey, GltfTableData& out) {
    if (nodeIdx < 0 || (uint32_t)nodeIdx >= c.m->nodes_count)
        return;
    const tg3_node& n = c.m->nodes[nodeIdx];
    Transform t{};
    if (!nodePose(n, t)) {
        gltfWarn(c.fileBase, "node " + s(n.name) + ": degenerate transform");
        return;
    }
    const std::string key = uniqueNameT(c, s(n.name).empty() ? "node_" + std::to_string(nodeIdx) : s(n.name));
    c.nodeKeys[nodeIdx] = key;
    auto& node = out.nodes[key];
    out.keys.push_back(key);
    if (!parentKey.empty())
        node["Parent"] = {fStr("e", parentKey)};
    const float pv[3] = {t.pos.x, t.pos.y, t.pos.z};
    const float sv[3] = {t.scale.x, t.scale.y, t.scale.z};
    const float qv[4] = {t.quat.x, t.quat.y, t.quat.z, t.quat.w};
    node["Transform"] = {fVec("pos", pv, 3), fVec("scale", sv, 3), fVec("quat", qv, 4)};
    if (n.mesh >= 0 && (uint32_t)n.mesh < c.m->meshes_count) {
        const tg3_mesh& gm = c.m->meshes[n.mesh];
        const std::string mName = s(gm.name);
        int32_t skin = n.skin;
        if (skin < 0 && c.m->skins_count == 1)
            skin = 0;
        for (uint32_t i = 0; i < gm.primitives_count; ++i) {
            const tg3_primitive& p = gm.primitives[i];
            const bool skinned = jointAcc(p) >= 0 && skin >= 0;
            Mesh pm;
            std::string pwarn;
            if (skinned) {
                const int nJ = (int)c.m->skins[skin].joints_count;
                const bool ok = readSkinnedMesh(*c.m, gm, p, nJ, pm, pwarn);
                if (!pwarn.empty()) {
                    std::string wmsg = "mesh ";
                    wmsg += mName;
                    wmsg += " primitive ";
                    wmsg += std::to_string(i);
                    wmsg += ": ";
                    wmsg += pwarn;
                    gltfWarn(c.fileBase, wmsg);
                }
                if (!ok || pm.vertexCount() == 0)
                    continue;
            } else {
                if (jointAcc(p) >= 0) {
                    std::string wmsg = "skinned mesh ";
                    wmsg += mName;
                    wmsg += ": no usable skin, using bind pose";
                    gltfWarn(c.fileBase, wmsg);
                }
                const bool ok = packPrimitive(*c.m, gm, p, pm, pwarn);
                if (!pwarn.empty()) {
                    std::string wmsg = "mesh ";
                    wmsg += mName;
                    wmsg += " primitive ";
                    wmsg += std::to_string(i);
                    wmsg += ": ";
                    wmsg += pwarn;
                    gltfWarn(c.fileBase, wmsg);
                }
                if (!ok || pm.vertexCount() == 0)
                    continue;
            }
            std::string pk = key;
            std::unordered_map<std::string, CompFields>* pn;
            if (i > 0) {
                pk = uniqueNameT(c, key + "__" + std::to_string(i));
                out.keys.push_back(pk);
                auto& sn = out.nodes[pk];
                sn["Parent"] = {fStr("e", key)};
                pn = &sn;
            } else {
                pn = &node;
            }
            CompFields gf;
            if (!pm.pos.empty())
                gf.push_back(fArr("pos", pm.pos));
            if (!pm.nrm.empty())
                gf.push_back(fArr("nrm", pm.nrm));
            if (!pm.uv.empty())
                gf.push_back(fArr("uv", pm.uv));
            CompField ix;
            ix.name = "idx";
            ix.isArr = true;
            for (uint32_t v : pm.indices)
                ix.arr.push_back((float)v);
            ix.n = (int)ix.arr.size();
            gf.push_back(std::move(ix));
            if (!pm.joints.empty()) {
                CompField jf;
                jf.name = "joints";
                jf.isArr = true;
                for (uint32_t v : pm.joints)
                    jf.arr.push_back((float)v);
                jf.n = (int)jf.arr.size();
                gf.push_back(std::move(jf));
                gf.push_back(fArr("weights", pm.weights));
            }
            (*pn)["Geometry"] = std::move(gf);
            (*pn)["Renderable"] = {};
            const std::string mk = matKeyFor(c, p.material, out);
            if (!mk.empty())
                (*pn)["MaterialRef"] = {fStr("material", mk)};
            if (skinned) {
                auto& meshes = c.skinMeshes[skin];
                if (meshes.empty())
                    c.skinPlacement[skin] = pk;
                meshes.push_back(pk);
            }
        }
    }
    for (uint32_t i = 0; i < n.children_count; ++i)
        nodeToTable(c, n.children[i], key, out);
}

// one animation's channels into a clip's flat arrays; targetName(nodeIdx) returns "" to skip a channel.
// glTF CUBICSPLINE output layout is [outT_i, v_i, inT_{i+1}] (count = 3*n*comps).
template <typename NameFn>
void extractAnim(const tg3_model& m, uint32_t animIdx, const std::string& fileBase, NameFn&& targetName,
                 AnimationClip& clip) {
    const tg3_animation& a = m.animations[animIdx];
    for (uint32_t ci = 0; ci < a.channels_count; ++ci) {
        const tg3_animation_channel& ch = a.channels[ci];
        const std::string pth = s(ch.target.path);
        const char* field = nullptr;
        int comps = 0;
        if (pth == "translation") {
            field = "pos";
            comps = 3;
        } else if (pth == "rotation") {
            field = "quat";
            comps = 4;
        } else if (pth == "scale") {
            field = "scale";
            comps = 3;
        } else {
            gltfWarn(fileBase, "animation channel path '" + pth + "' is not supported (skipped)");
            continue;
        }
        if (ch.sampler < 0 || (uint32_t)ch.sampler >= a.samplers_count) {
            gltfWarn(fileBase, "animation channel has no sampler (skipped)");
            continue;
        }
        const tg3_animation_sampler& sm = a.samplers[ch.sampler];
        std::vector<float> tin, tout;
        if (!readAccessor(m, sm.input, 1, tin) || tin.empty() ||
            std::adjacent_find(tin.begin(), tin.end(), [](float x, float y) { return x >= y; }) != tin.end()) {
            gltfWarn(fileBase, "animation channel: bad or non-ascending input times (skipped)");
            continue;
        }
        const int nKeys = (int)tin.size();
        const std::string ip = s(sm.interpolation);
        int iv = 0;
        if (ip == "STEP")
            iv = 1;
        else if (ip == "CUBICSPLINE")
            iv = 2;
        else if (!ip.empty() && ip != "LINEAR")
            gltfWarn(fileBase, "animation channel: unknown interpolation '" + ip + "' (using linear)");
        const size_t want = (size_t)nKeys * (size_t)comps * (iv == 2 ? 3 : 1);
        if (!readAccessor(m, sm.output, comps, tout) || tout.size() != want) {
            gltfWarn(fileBase, "animation channel: bad output accessor (skipped)");
            continue;
        }
        const std::string tn = targetName(ch.target.node);
        if (tn.empty()) {
            gltfWarn(fileBase, "animation channel: target node has no usable name (skipped)");
            continue;
        }
        clip.targets.push_back(tn + ".Transform." + field);
        clip.interps.push_back((float)iv);
        clip.widths.push_back(field == "quat" ? 4 : 3);
        if (clip.trackStart.empty())
            clip.trackStart.push_back(0.0f);
        clip.times.insert(clip.times.end(), tin.begin(), tin.end());
        if (iv == 2) {
            std::vector<float> vals;
            vals.reserve((size_t)nKeys * (size_t)comps);
            for (int k = 0; k < nKeys - 1; ++k) {
                const float* seg = tout.data() + (size_t)3 * k * (size_t)comps;
                clip.tangents.insert(clip.tangents.end(), seg, seg + comps);                 // outT_k
                vals.insert(vals.end(), seg + comps, seg + 2 * comps);                       // v_k
                clip.tangents.insert(clip.tangents.end(), seg + 2 * comps, seg + 3 * comps); // inT_{k+1}
            }
            const float* last = tout.data() + (size_t)3 * (nKeys - 1) * (size_t)comps;
            vals.insert(vals.end(), last + comps, last + 2 * comps); // v_{n-1}
            clip.values.insert(clip.values.end(), vals.begin(), vals.end());
        } else {
            clip.values.insert(clip.values.end(), tout.begin(), tout.end());
        }
        clip.trackStart.push_back((float)clip.times.size());
    }
}

std::string nodeNameOrIdx(const tg3_model& m, int32_t ni) {
    if (ni < 0 || (uint32_t)ni >= m.nodes_count)
        return "";
    const std::string nn = s(m.nodes[ni].name);
    return nn.empty() ? "node" + std::to_string(ni) : nn;
}

int32_t skinOfNode(const tg3_model& m, int32_t ni) {
    if (ni < 0 || (uint32_t)ni >= m.nodes_count)
        return -1;
    const int32_t sk = m.nodes[ni].skin;
    if (sk >= 0)
        return sk;
    return m.skins_count == 1 ? 0 : -1;
}

} // namespace

entt::entity loadGltf(entt::registry& reg, entt::entity e, const std::string& path, const std::string& ns,
                      std::string& err) {
    tg3_model model;
    std::string fileBase, baseDir, fileId;
    if (!parseGltfFile(path, model, fileBase, baseDir, fileId, err))
        return entt::null;
    const int32_t sceneIdx =
        model.default_scene >= 0 && (uint32_t)model.default_scene < model.scenes_count ? model.default_scene : 0;
    const tg3_scene& scene = model.scenes[sceneIdx];
    if (!scene.nodes_count) {
        err = "gltf scene has no nodes";
        tg3_model_free(&model);
        return entt::null;
    }
    if (!reg.try_get<Transform>(e))
        reg.emplace<Transform>(e);
    GltfCtx c{reg, &model, fileBase, fileId, baseDir, e, {}, {}};
    c.namePrefix = (ns.empty() ? fileBase : ns) + "/";
    c.materials.assign(model.materials_count, entt::null);
    c.nodeEntities.assign(model.nodes_count, entt::null);
    c.skinChars.assign(model.skins_count, entt::null);
    for (uint32_t i = 0; i < scene.nodes_count; ++i)
        buildNode(c, scene.nodes[i], e);
    finishSkinned(c);
    const std::string prefix = c.namePrefix;
    for (uint32_t ai = 0; ai < model.animations_count; ++ai) {
        AnimationClip clip;
        extractAnim(
            model, ai, fileBase,
            [&](int32_t ni) { return nodeNameOrIdx(model, ni).empty() ? "" : prefix + nodeNameOrIdx(model, ni); },
            clip);
        if (clip.targets.empty())
            continue;
        const std::string aname =
            s(model.animations[ai].name).empty() ? "anim" + std::to_string(ai) : s(model.animations[ai].name);
        clip.duration = animDuration(clip.trackStart, clip.times);
        entt::entity ce = reg.create();
        setName(reg, ce, prefix + aname + "_clip");
        reg.emplace<AnimationClip>(ce, std::move(clip));
        // player: child of the first skinned target node's placement (or the root when none)
        entt::entity anchor = entt::null;
        const tg3_animation& a = model.animations[ai];
        for (uint32_t ci = 0; ci < a.channels_count && anchor == entt::null; ++ci) {
            const int32_t sk = skinOfNode(model, a.channels[ci].target.node);
            if (sk >= 0 && c.skinChars[sk] != entt::null)
                anchor = reg.get<Skeleton>(c.skinChars[sk]).placement;
        }
        if (anchor == entt::null)
            anchor = e;
        entt::entity pe = reg.create();
        setName(reg, pe, prefix + aname);
        reg.emplace<Parent>(pe, anchor);
        reg.emplace<AnimationPlayer>(pe, AnimationPlayer{ce});
    }
    tg3_model_free(&model);
    return e;
}

bool gltfToData(const std::string& path, const std::string& ns, GltfTableData& out, std::string& err) {
    tg3_model model;
    std::string fileBase, baseDir, fileId;
    if (!parseGltfFile(path, model, fileBase, baseDir, fileId, err))
        return false;
    const int32_t sceneIdx =
        model.default_scene >= 0 && (uint32_t)model.default_scene < model.scenes_count ? model.default_scene : 0;
    const tg3_scene& scene = model.scenes[sceneIdx];
    if (!scene.nodes_count) {
        err = "gltf scene has no nodes";
        tg3_model_free(&model);
        return false;
    }
    GltfTblCtx c{&model, fileBase, fileId, baseDir, {}, {}, {}, {}, {}, {}};
    c.ns = ns;
    for (uint32_t i = 0; i < scene.nodes_count; ++i)
        nodeToTable(c, scene.nodes[i], "", out);
    for (const auto& [skin, meshKeys] : c.skinMeshes) {
        const tg3_skin& sk = model.skins[skin];
        std::vector<std::string> boneNames, jointRefs;
        bool complete = true;
        for (uint32_t i = 0; i < sk.joints_count; ++i) {
            const int32_t ji = sk.joints[i];
            if ((uint32_t)ji >= model.nodes_count) {
                complete = false;
                break;
            }
            const auto nit = c.nodeKeys.find(ji);
            if (nit == c.nodeKeys.end()) {
                complete = false;
                break;
            }
            boneNames.push_back(s(model.nodes[ji].name));
            jointRefs.push_back(nit->second);
        }
        if (!complete) {
            gltfWarn(c.fileBase,
                     "skin " + std::to_string(skin) + ": a joint node is missing; skeleton skipped (bind pose)");
            continue;
        }
        const std::string key = uniqueNameT(c, s(sk.name).empty() ? "skin_" + std::to_string(skin) : s(sk.name));
        CompFields sf;
        sf.push_back(fStr("name", s(sk.name)));
        sf.push_back(fStrArr("boneNames", boneNames));
        sf.push_back(fStrArr("joints", jointRefs));
        const auto pit = c.skinPlacement.find(skin);
        if (pit != c.skinPlacement.end())
            sf.push_back(fStr("placement", pit->second));
        sf.push_back(fStrArr("meshes", meshKeys));
        out.nodes[key]["Skeleton"] = std::move(sf);
        out.keys.push_back(key);
    }
    for (uint32_t ai = 0; ai < model.animations_count; ++ai) {
        AnimationClip clip;
        extractAnim(
            model, ai, c.fileBase,
            [&](int32_t ni) {
                const auto it = c.nodeKeys.find(ni);
                return it != c.nodeKeys.end() ? it->second : "";
            },
            clip);
        if (clip.targets.empty())
            continue;
        const std::string aname =
            s(model.animations[ai].name).empty() ? "anim" + std::to_string(ai) : s(model.animations[ai].name);
        const std::string ck = uniqueNameT(c, aname + "_clip");
        CompFields cf;
        cf.push_back(fStrArr("targets", clip.targets));
        cf.push_back(fArr("interps", clip.interps));
        cf.push_back(fArr("trackStart", clip.trackStart));
        cf.push_back(fArr("times", clip.times));
        cf.push_back(fArr("values", clip.values));
        if (!clip.tangents.empty())
            cf.push_back(fArr("tangents", clip.tangents));
        out.nodes[ck]["AnimationClip"] = std::move(cf);
        out.keys.push_back(ck);
        const std::string pk = uniqueNameT(c, aname);
        auto& pn = out.nodes[pk];
        const tg3_animation& a = model.animations[ai];
        for (uint32_t ci = 0; ci < a.channels_count; ++ci) { // parent under the first skinned target's placement
            const int32_t sk = skinOfNode(model, a.channels[ci].target.node);
            if (sk < 0)
                continue;
            const auto pit = c.skinPlacement.find(sk);
            if (pit != c.skinPlacement.end()) {
                pn["Parent"] = {fStr("e", pit->second)};
                break;
            }
        }
        pn["AnimationPlayer"] = {fStr("clip", ck)};
        out.keys.push_back(pk);
    }
    tg3_model_free(&model);
    return true;
}
