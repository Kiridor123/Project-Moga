// Native glTF 2.0 (.glb) Custom Character Skin Loader & GPU-Skinned Renderer
// for Project Moga (Monster Hunter Tri Recomp).
//
// Features:
//  - Zero ROM modification: scans mods/skins/*.glb at runtime.
//  - Self-contained glTF 2.0 (.glb) binary + JSON + libpng RGBA texture loader.
//  - Automatic humanoid bone retargeter (supports SFM/Valve bip_*, Mixamo, VRM,
//    Blender, Unity, and generic humanoid rigs onto MH3's live ResMdl skeleton).
//  - Automatic A-pose <-> T-pose rest-pose directional alignment & height scaling.
//  - Hides ONLY the local hunter's vanilla body/armor parts while keeping the
//    equipped weapon and all other players' models 100% intact.
//  - Portable GLES 3.00 (#version 300 es) GPU skinning with Reversed-Z depth
//    testing, alpha-cutout support, and live MH3 scene lighting.

#include "custom_skins.h"

#include "aurora-main/lib/gl/gl.hpp"
#include "cheats.h"
#include "memory.h"
#include "native_frame_packet.h"
#include "native_shade_snapshot.h"

#include <png.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(__ANDROID__) || defined(ANDROID)
#include <android/log.h>
#define SKIN_LOG(...) __android_log_print(ANDROID_LOG_INFO, "MH3-CustomSkins", __VA_ARGS__)
#else
#define SKIN_LOG(...) do { std::fprintf(stderr, "[CustomSkins] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#endif

namespace {

// ============================================================================
// Constants & Guest Memory Helpers
// ============================================================================

constexpr uint32_t kCalcWorldCallback = 0x11Cu; // ScnMdlSimple: CalcWorld callback ptr
constexpr uint32_t kCharacterModel    = 0x118u; // MHchar: main body ScnMdlSimple
constexpr uint32_t kArmorCallbackVt   = 0x805BB334u; // Hunter armor/body/hair/face parts
constexpr uint32_t kWeaponCallbackVt  = 0x805BB318u; // Hunter weapon parts (never hidden)

inline bool InRam(uint32_t addr) {
    return (addr >= 0x80000000u && addr < 0x81800000u) ||
           (addr >= 0x90000000u && addr < 0x94000000u);
}

inline bool IsLocalPlayerPlw(uint32_t plw) {
    if (!InRam(plw)) return false;
    const uint8_t myIdx = Memory::Read8(0x8065AA87u);
    const uint32_t myPlw = Cheats::MoveWork(Cheats::Kind::Player, myIdx);
    if (myPlw != 0) return plw == myPlw;
    return Memory::Read8(plw + 8u) == myIdx;
}

std::string ReadGuestCString(uint32_t addr, size_t maxLen = 64) {
    if (!InRam(addr)) return {};
    std::string out;
    out.reserve(32);
    for (size_t i = 0; i < maxLen; ++i) {
        if (!Memory::Contains(addr + uint32_t(i), 1)) break;
        const uint8_t ch = Memory::Read8(addr + uint32_t(i));
        if (ch == 0) break;
        if (ch >= 0x20 && ch < 0x7F) out.push_back(char(ch));
    }
    return out;
}

// ============================================================================
// Lightweight 3D Math (Vec3, Mat3, Mat34 row-major, Quat)
// ============================================================================

struct Vec3 {
    float x = 0.f, y = 0.f, z = 0.f;
};

inline Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 Cross(Vec3 a, Vec3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float Length(Vec3 a) { return std::sqrt(Dot(a, a)); }
inline Vec3 Normalize(Vec3 a) {
    const float l = Length(a);
    return l > 1e-6f ? Vec3{a.x / l, a.y / l, a.z / l} : Vec3{0.f, 0.f, 0.f};
}

struct Mat3 {
    float m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}; // row-major 3x3
};

struct Mat34 {
    float m[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; // row-major 3x4
};

inline Mat3 Mat3Identity() { return Mat3{}; }

inline Mat3 Mat3Mul(const Mat3& a, const Mat3& b) {
    Mat3 o{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            o.m[r * 3 + c] = a.m[r * 3 + 0] * b.m[0 * 3 + c] +
                             a.m[r * 3 + 1] * b.m[1 * 3 + c] +
                             a.m[r * 3 + 2] * b.m[2 * 3 + c];
        }
    }
    return o;
}

inline Mat3 Mat3Transpose(const Mat3& a) {
    return Mat3{{
        a.m[0], a.m[3], a.m[6],
        a.m[1], a.m[4], a.m[7],
        a.m[2], a.m[5], a.m[8],
    }};
}

inline Vec3 Mat3MulVec(const Mat3& a, Vec3 v) {
    return {
        a.m[0] * v.x + a.m[1] * v.y + a.m[2] * v.z,
        a.m[3] * v.x + a.m[4] * v.y + a.m[5] * v.z,
        a.m[6] * v.x + a.m[7] * v.y + a.m[8] * v.z,
    };
}

inline Mat3 Mat3Orthonormalize(const Mat34& src) {
    Vec3 c0{src.m[0], src.m[4], src.m[8]};
    Vec3 c1{src.m[1], src.m[5], src.m[9]};
    Vec3 c2{src.m[2], src.m[6], src.m[10]};
    c0 = Normalize(c0);
    if (Length(c0) < 0.5f) return Mat3Identity();
    c1 = Normalize(c1 - c0 * Dot(c0, c1));
    if (Length(c1) < 0.5f) return Mat3Identity();
    c2 = Cross(c0, c1);
    return Mat3{{
        c0.x, c1.x, c2.x,
        c0.y, c1.y, c2.y,
        c0.z, c1.z, c2.z,
    }};
}

// Shortest-arc 3x3 rotation mapping unit vector `from` onto unit vector `to`.
Mat3 Mat3FromTo(Vec3 from, Vec3 to) {
    from = Normalize(from);
    to = Normalize(to);
    if (Length(from) < 0.5f || Length(to) < 0.5f) return Mat3Identity();
    const float c = std::clamp(Dot(from, to), -1.0f, 1.0f);
    if (c > 0.9999f) return Mat3Identity();
    if (c < -0.9999f) {
        // 180-degree rotation around any orthogonal axis
        Vec3 axis = Cross(Vec3{1.f, 0.f, 0.f}, from);
        if (Length(axis) < 1e-4f) axis = Cross(Vec3{0.f, 1.f, 0.f}, from);
        axis = Normalize(axis);
        const float x = axis.x, y = axis.y, z = axis.z;
        return Mat3{{
            2 * x * x - 1, 2 * x * y,     2 * x * z,
            2 * y * x,     2 * y * y - 1, 2 * y * z,
            2 * z * x,     2 * z * y,     2 * z * z - 1,
        }};
    }
    const Vec3 v = Cross(from, to);
    const float k = 1.0f / (1.0f + c);
    const float vx = v.x, vy = v.y, vz = v.z;
    // I + [v]_x + [v]_x^2 * k
    return Mat3{{
        1.f + k * (-vy * vy - vz * vz), -vz + k * (vx * vy),            vy + k * (vx * vz),
        vz + k * (vy * vx),             1.f + k * (-vx * vx - vz * vz), -vx + k * (vy * vz),
        -vy + k * (vz * vx),            vx + k * (vz * vy),             1.f + k * (-vx * vx - vy * vy),
    }};
}

// Extract slerp-like blended rotation between Identity and R by factor t in [0, 1]
Mat3 Mat3LerpFromIdentity(const Mat3& r, float t) {
    if (t <= 0.001f) return Mat3Identity();
    if (t >= 0.999f) return r;
    // Convert R to axis-angle and scale angle by t
    const float trace = std::clamp(r.m[0] + r.m[4] + r.m[8], -1.0f, 3.0f);
    const float cosA = std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f);
    const float angle = std::acos(cosA);
    if (angle < 1e-4f) return Mat3Identity();
    const float s = 2.0f * std::sin(angle);
    if (std::fabs(s) < 1e-5f) return Mat3Identity();
    Vec3 axis = Normalize(Vec3{(r.m[7] - r.m[5]) / s, (r.m[2] - r.m[6]) / s, (r.m[3] - r.m[1]) / s});
    const float a = angle * t;
    const float ca = std::cos(a), sa = std::sin(a), omc = 1.0f - ca;
    const float x = axis.x, y = axis.y, z = axis.z;
    return Mat3{{
        ca + x * x * omc,     x * y * omc - z * sa, x * z * omc + y * sa,
        y * x * omc + z * sa, ca + y * y * omc,     y * z * omc - x * sa,
        z * x * omc - y * sa, z * y * omc + x * sa, ca + z * z * omc,
    }};
}

Mat34 Mat34Mul(const Mat34& a, const Mat34& b) {
    Mat34 o{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            o.m[r * 4 + c] = a.m[r * 4 + 0] * b.m[0 * 4 + c] +
                             a.m[r * 4 + 1] * b.m[1 * 4 + c] +
                             a.m[r * 4 + 2] * b.m[2 * 4 + c];
        }
        o.m[r * 4 + 3] += a.m[r * 4 + 3];
    }
    return o;
}

bool Mat34Invert(const Mat34& s, Mat34& out) {
    const float a = s.m[0], b = s.m[1], c = s.m[2], tx = s.m[3];
    const float d = s.m[4], e = s.m[5], f = s.m[6], ty = s.m[7];
    const float g = s.m[8], h = s.m[9], i = s.m[10], tz = s.m[11];
    const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (std::fabs(det) < 1e-8f || !std::isfinite(det)) return false;
    const float id = 1.0f / det;
    const float r00 = (e * i - f * h) * id, r01 = (c * h - b * i) * id, r02 = (b * f - c * e) * id;
    const float r10 = (f * g - d * i) * id, r11 = (a * i - c * g) * id, r12 = (c * d - a * f) * id;
    const float r20 = (d * h - e * g) * id, r21 = (b * g - a * h) * id, r22 = (a * e - b * d) * id;
    out.m[0] = r00; out.m[1] = r01; out.m[2] = r02; out.m[3]  = -(r00 * tx + r01 * ty + r02 * tz);
    out.m[4] = r10; out.m[5] = r11; out.m[6] = r12; out.m[7]  = -(r10 * tx + r11 * ty + r12 * tz);
    out.m[8] = r20; out.m[9] = r21; out.m[10] = r22; out.m[11] = -(r20 * tx + r21 * ty + r22 * tz);
    return true;
}

Mat34 Mat34FromTRS(Vec3 t, const float q[4], Vec3 s) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;
    Mat34 o{};
    o.m[0] = (1.f - 2.f * (yy + zz)) * s.x;
    o.m[1] = (2.f * (xy - wz)) * s.y;
    o.m[2] = (2.f * (xz + wy)) * s.z;
    o.m[3] = t.x;
    o.m[4] = (2.f * (xy + wz)) * s.x;
    o.m[5] = (1.f - 2.f * (xx + zz)) * s.y;
    o.m[6] = (2.f * (yz - wx)) * s.z;
    o.m[7] = t.y;
    o.m[8] = (2.f * (xz - wy)) * s.x;
    o.m[9] = (2.f * (yz + wx)) * s.y;
    o.m[10] = (1.f - 2.f * (xx + yy)) * s.z;
    o.m[11] = t.z;
    return o;
}

Mat34 ReadGuestMat34(uint32_t addr) {
    Mat34 out{};
    for (int k = 0; k < 12; ++k) {
        out.m[k] = MemoryInline::FlatReadFloat32(addr + uint32_t(k * 4));
    }
    return out;
}

// ============================================================================
// Minimal Self-Contained JSON Parser (RFC 8259 subset for glTF 2.0)
// ============================================================================

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonValue> arr;
    std::vector<std::pair<std::string, JsonValue>> obj;

    const JsonValue* Get(const char* key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
    int Int(const char* key, int def = -1) const {
        const auto* v = Get(key);
        return (v && v->type == Type::Number) ? int(v->num) : def;
    }
    float Float(const char* key, float def = 0.f) const {
        const auto* v = Get(key);
        return (v && v->type == Type::Number) ? float(v->num) : def;
    }
    bool Bool(const char* key, bool def = false) const {
        const auto* v = Get(key);
        return (v && v->type == Type::Bool) ? v->b : def;
    }
    std::string Str(const char* key, const char* def = "") const {
        const auto* v = Get(key);
        return (v && v->type == Type::String) ? v->str : std::string(def);
    }
};

class JsonParser {
  public:
    JsonParser(const char* data, size_t len) : s_(data), len_(len), pos_(0) {}

    bool Parse(JsonValue& out) {
        SkipWs();
        if (!ParseValue(out)) return false;
        return true;
    }

  private:
    const char* s_;
    size_t len_, pos_;

    void SkipWs() {
        while (pos_ < len_ && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n'))
            ++pos_;
    }

    bool ParseValue(JsonValue& out) {
        SkipWs();
        if (pos_ >= len_) return false;
        const char c = s_[pos_];
        if (c == '{') return ParseObject(out);
        if (c == '[') return ParseArray(out);
        if (c == '"') {
            out.type = JsonValue::Type::String;
            return ParseString(out.str);
        }
        if (c == 't' && pos_ + 4 <= len_ && std::memcmp(s_ + pos_, "true", 4) == 0) {
            out.type = JsonValue::Type::Bool; out.b = true; pos_ += 4; return true;
        }
        if (c == 'f' && pos_ + 5 <= len_ && std::memcmp(s_ + pos_, "false", 5) == 0) {
            out.type = JsonValue::Type::Bool; out.b = false; pos_ += 5; return true;
        }
        if (c == 'n' && pos_ + 4 <= len_ && std::memcmp(s_ + pos_, "null", 4) == 0) {
            out.type = JsonValue::Type::Null; pos_ += 4; return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out);
        return false;
    }

    bool ParseString(std::string& out) {
        if (pos_ >= len_ || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < len_) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\' && pos_ < len_) {
                char e = s_[pos_++];
                switch (e) {
                case '"': case '\\': case '/': out.push_back(e); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    if (pos_ + 4 <= len_) {
                        unsigned code = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = s_[pos_++];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code |= unsigned(h - '0');
                            else if (h >= 'a' && h <= 'f') code |= unsigned(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code |= unsigned(h - 'A' + 10);
                        }
                        if (code < 0x80) out.push_back(char(code));
                        else out.push_back('?');
                    }
                    break;
                default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseNumber(JsonValue& out) {
        const size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        while (pos_ < len_ && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < len_ && s_[pos_] == '.') {
            ++pos_;
            while (pos_ < len_ && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < len_ && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < len_ && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            while (pos_ < len_ && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        std::string tmp(s_ + start, pos_ - start);
        char* endPtr = nullptr;
        out.type = JsonValue::Type::Number;
        out.num = std::strtod(tmp.c_str(), &endPtr);
        return endPtr != tmp.c_str();
    }

    bool ParseArray(JsonValue& out) {
        ++pos_; // '['
        out.type = JsonValue::Type::Array;
        SkipWs();
        if (pos_ < len_ && s_[pos_] == ']') { ++pos_; return true; }
        while (pos_ < len_) {
            JsonValue elem;
            if (!ParseValue(elem)) return false;
            out.arr.push_back(std::move(elem));
            SkipWs();
            if (pos_ < len_ && s_[pos_] == ',') { ++pos_; continue; }
            if (pos_ < len_ && s_[pos_] == ']') { ++pos_; return true; }
            return false;
        }
        return false;
    }

    bool ParseObject(JsonValue& out) {
        ++pos_; // '{'
        out.type = JsonValue::Type::Object;
        SkipWs();
        if (pos_ < len_ && s_[pos_] == '}') { ++pos_; return true; }
        while (pos_ < len_) {
            SkipWs();
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (pos_ >= len_ || s_[pos_] != ':') return false;
            ++pos_;
            JsonValue val;
            if (!ParseValue(val)) return false;
            out.obj.emplace_back(std::move(key), std::move(val));
            SkipWs();
            if (pos_ < len_ && s_[pos_] == ',') { ++pos_; continue; }
            if (pos_ < len_ && s_[pos_] == '}') { ++pos_; return true; }
            return false;
        }
        return false;
    }
};

// ============================================================================
// libpng Memory Decoder -> RGBA8
// ============================================================================

struct PngMemCursor {
    const uint8_t* data;
    size_t size;
    size_t pos;
};

void PngReadCallback(png_structp pngPtr, png_bytep outBytes, png_size_t byteCount) {
    auto* cur = static_cast<PngMemCursor*>(png_get_io_ptr(pngPtr));
    if (!cur || cur->pos + byteCount > cur->size) {
        png_error(pngPtr, "PNG EOF");
        return;
    }
    std::memcpy(outBytes, cur->data + cur->pos, byteCount);
    cur->pos += byteCount;
}

bool DecodePngRGBA(const uint8_t* bytes, size_t size, uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba) {
    if (!bytes || size < 8 || png_sig_cmp(bytes, 0, 8) != 0) return false;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, nullptr, nullptr); return false; }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    PngMemCursor cur{bytes, size, 0};
    png_set_read_fn(png, &cur, PngReadCallback);
    png_read_info(png, info);

    outW = png_get_image_width(png, info);
    outH = png_get_image_height(png, info);
    const png_byte colorType = png_get_color_type(png, info);
    const png_byte bitDepth = png_get_bit_depth(png, info);

    if (bitDepth == 16) png_set_strip_16(png);
    if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (colorType == PNG_COLOR_TYPE_RGB || colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    png_read_update_info(png, info);

    outRgba.resize(size_t(outW) * size_t(outH) * 4u);
    std::vector<png_bytep> rows(outH);
    for (uint32_t y = 0; y < outH; ++y)
        rows[y] = outRgba.data() + size_t(y) * size_t(outW) * 4u;

    png_read_image(png, rows.data());
    png_destroy_read_struct(&png, &info, nullptr);
    return true;
}

// ============================================================================
// Canonical Humanoid Skeleton Classification
// ============================================================================

enum class CanonicalBone : int {
    None = -1,
    Hips = 0,
    Spine,
    Spine1,
    Spine2,
    Chest,
    Neck,
    Head,
    ShoulderL,
    UpperArmL,
    LowerArmL,
    HandL,
    ShoulderR,
    UpperArmR,
    LowerArmR,
    HandR,
    UpperLegL,
    LowerLegL,
    FootL,
    ToeL,
    UpperLegR,
    LowerLegR,
    FootR,
    ToeR,
    Count
};

constexpr int kCanonicalCount = int(CanonicalBone::Count);

std::string ToLowerAscii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ContainsAny(const std::string& s, std::initializer_list<const char*> tokens) {
    for (const char* t : tokens) {
        if (s.find(t) != std::string::npos) return true;
    }
    return false;
}

// Determine side from bone name (-1 = Left, +1 = Right, 0 = Center/Unknown)
int DetectNameSide(const std::string& low) {
    auto startsWith = [&](const char* pre) {
        const size_t n = std::strlen(pre);
        return low.size() >= n && low.compare(0, n, pre) == 0;
    };
    auto endsWith = [&](const char* suf) {
        const size_t n = std::strlen(suf);
        return low.size() >= n && low.compare(low.size() - n, n, suf) == 0;
    };
    if (low.find("left") != std::string::npos ||
        endsWith("_l") || endsWith(".l") || endsWith("-l") || endsWith(" l") ||
        startsWith("l_") || startsWith("l.") || startsWith("l-") || startsWith("l ") ||
        low.find("_l_") != std::string::npos || low.find(".l.") != std::string::npos ||
        low.find("-l-") != std::string::npos || low.find(" l ") != std::string::npos)
        return -1;
    if (low.find("right") != std::string::npos ||
        endsWith("_r") || endsWith(".r") || endsWith("-r") || endsWith(" r") ||
        startsWith("r_") || startsWith("r.") || startsWith("r-") || startsWith("r ") ||
        low.find("_r_") != std::string::npos || low.find(".r.") != std::string::npos ||
        low.find("-r-") != std::string::npos || low.find(" r ") != std::string::npos)
        return +1;
    return 0;
}

CanonicalBone ClassifyGlbBoneName(const std::string& rawName) {
    const std::string low = ToLowerAscii(rawName);
    if (low.empty() || low[0] == '+' || low == "root" || low == "armature" || low == "reference" || low == "root ground" ||
        low.find("implicit") != std::string::npos)
        return CanonicalBone::None;

    // Exclude accessory/skirt/hair/finger/face/breast/corrective helper bones from driving core limbs.
    // IMPORTANT: Never use bare "ear" here — it matches "forearm" (for-ear-m)!
    if (ContainsAny(low, {"skirt", "ribbon", "breast", "boob", "bust", "hair", "ponytail", "cloth", "cape",
                          "jaw", "chin", "tongue", "mouth", "teeth", "tooth", "nose", "nostril", "forehead",
                          "headband", "eye", "brow", "lip", "cheek", "earring", "earlobe", "_ear", "ear_", ".ear", "ear.", " ear",
                          "weapon", "sheath", "thumb", "index", "middle", "ring", "pinky", "little", "finger", "f_",
                          "adj", "twist", "helper", "hlp_", "corrective", "tweak", "pad", "armor", "shoulderbicep", "ik_", "_ik", "_fk", "fk_",
                          "ctrl", " ctr", "_ctr", "carpal", "_aux", "aux", "roll", "reverse", "unused",
                          "footd", "foot_d", "hand0", "hand1", "hand2", "hand3", "hand4", "hand5", "hand6", "hand7", "hand8", "hand9"}))
        return CanonicalBone::None;

    const int side = DetectNameSide(low);

    if (ContainsAny(low, {"pelvis", "hips", "hip"}) && side == 0) return CanonicalBone::Hips;
    if (low.find("spine_3") != std::string::npos || low.find("spine3") != std::string::npos ||
        low.find("upperchest") != std::string::npos || low.find("upper_chest") != std::string::npos ||
        low.find("spine upper") != std::string::npos || low.find("spine_upper") != std::string::npos)
        return CanonicalBone::Chest;
    if (low.find("spine_2") != std::string::npos || low.find("spine2") != std::string::npos ||
        low.find("chest") != std::string::npos)
        return CanonicalBone::Spine2;
    if (low.find("spine_1") != std::string::npos || low.find("spine1") != std::string::npos)
        return CanonicalBone::Spine1;
    if (ContainsAny(low, {"spine_0", "spine0", "spine lower", "spine_lower", "spine", "waist", "torso"}))
        return CanonicalBone::Spine;

    // Head/Neck: handle XNALara/XPS "head neck upper" & "head root" cleanly before bare "neck"
    if (ContainsAny(low, {"neck upper", "neck_upper", "head root", "head_root"}))
        return CanonicalBone::Head;
    if (ContainsAny(low, {"neck"}))
        return CanonicalBone::Neck;
    if (ContainsAny(low, {"head"}))
        return CanonicalBone::Head;

    if (side != 0) {
        const bool isL = (side < 0);
        // XNALara/XPS uses "arm left shoulder 1" (clavicle) and "arm left shoulder 2" (upper arm)
        if (ContainsAny(low, {"shoulder 2", "shoulder_2", "shoulder2", "upperarm", "upper_arm", "arm_upper", "uparm", "uarm", "bicep", "humerus"}))
            return isL ? CanonicalBone::UpperArmL : CanonicalBone::UpperArmR;
        if (ContainsAny(low, {"collar", "clavicle", "shoulder"}))
            return isL ? CanonicalBone::ShoulderL : CanonicalBone::ShoulderR;
        if (ContainsAny(low, {"lowerarm", "lower_arm", "forearm", "elbow", "arm_lower", "loarm", "larm"}))
            return isL ? CanonicalBone::LowerArmL : CanonicalBone::LowerArmR;
        if (ContainsAny(low, {"hand", "wrist"}))
            return isL ? CanonicalBone::HandL : CanonicalBone::HandR;
        // Check foot/ankle/toe BEFORE generic "leg" so "leg left ankle" and "leg left toes" map accurately!
        if (ContainsAny(low, {"foot", "ankle"}))
            return isL ? CanonicalBone::FootL : CanonicalBone::FootR;
        if (ContainsAny(low, {"toe", "ball"}))
            return isL ? CanonicalBone::ToeL : CanonicalBone::ToeR;
        if (ContainsAny(low, {"thigh", "upperleg", "upper_leg", "upleg", "hip"}))
            return isL ? CanonicalBone::UpperLegL : CanonicalBone::UpperLegR;
        if (ContainsAny(low, {"knee", "calf", "shin", "lowerleg", "lower_leg", "leg"}))
            return isL ? CanonicalBone::LowerLegL : CanonicalBone::LowerLegR;
        // Generic Mixamo/Injustice "LeftArm" / "RightArm"
        if (low.find("arm") != std::string::npos)
            return isL ? CanonicalBone::UpperArmL : CanonicalBone::UpperArmR;
    }

    return CanonicalBone::None;
}

// ============================================================================
// Loaded GLB Skin Asset (CPU + lazy GPU resources)
// ============================================================================

struct SkinVertex {
    float px, py, pz;
    float nx, ny, nz;
    float u, v;
    uint8_t j[4];
    float w[4];
};

struct SkinPrimitiveCpu {
    std::vector<SkinVertex> vertices;
    std::vector<uint32_t> indices;
    int textureIndex = -1;
    float baseColor[4] = {1.f, 1.f, 1.f, 1.f};
    float alphaCutoff = 0.0f; // > 0 => alpha mask discard
    bool doubleSided = true;
};

struct SkinTextureCpu {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
};

struct SkinBone {
    std::string name;
    int parent = -1;
    Vec3 bindPos{};            // Global bind position in glTF space (+Y up, +Z forward, feet at Y=0)
    CanonicalBone canonical = CanonicalBone::None;
};

struct SkinAsset {
    std::string path;
    uint64_t fileStamp = 0;
    std::vector<SkinPrimitiveCpu> primitives;
    std::vector<SkinTextureCpu> textures;
    std::vector<SkinBone> bones;
    std::vector<int> topoOrder; // Parent-before-child traversal order
    float minY = 0.f, maxY = 1.68f, pelvisY = 0.94f;
    bool valid = false;
};

// GPU objects owned strictly by the render thread
struct SkinPrimitiveGpu {
    GLuint vao = 0;
    GLuint vbo = 0;
    GLuint ebo = 0;
    GLsizei indexCount = 0;
    int textureIndex = -1;
    float baseColor[4] = {1.f, 1.f, 1.f, 1.f};
    float alphaCutoff = 0.0f;
    bool doubleSided = true;
};

struct SkinGpuAsset {
    std::string path;
    uint64_t fileStamp = 0;
    std::vector<SkinPrimitiveGpu> primitives;
    std::vector<GLuint> textures;
    bool uploaded = false;
};

uint64_t ComputeFileStamp(const std::string& path) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec) return 0;
    const auto wt = std::filesystem::last_write_time(path, ec);
    if (ec) return uint64_t(sz);
    const uint64_t ticks = uint64_t(wt.time_since_epoch().count());
    return (ticks ^ (uint64_t(sz) * 1099511628211ULL)) | 1ULL;
}

// ============================================================================
// GLB File Loader
// ============================================================================

inline uint32_t ReadLE32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint16_t ReadLE16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}
inline float ReadLEFloat(const uint8_t* p) {
    uint32_t u = ReadLE32(p);
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

struct AccessorView {
    const uint8_t* data = nullptr;
    size_t count = 0;
    size_t stride = 0;
    int compType = 0;
    int numComps = 0;
};

bool ResolveAccessor(const JsonValue& root, const std::vector<uint8_t>& bin, int accIdx, AccessorView& out) {
    const auto* accs = root.Get("accessors");
    const auto* bvs = root.Get("bufferViews");
    if (!accs || !bvs || accIdx < 0 || size_t(accIdx) >= accs->arr.size()) return false;
    const auto& acc = accs->arr[accIdx];
    const int bvIdx = acc.Int("bufferView");
    if (bvIdx < 0 || size_t(bvIdx) >= bvs->arr.size()) return false;
    const auto& bv = bvs->arr[bvIdx];

    const size_t bvOff = size_t(std::max(0, bv.Int("byteOffset", 0)));
    const size_t bvLen = size_t(std::max(0, bv.Int("byteLength", 0)));
    const size_t accOff = size_t(std::max(0, acc.Int("byteOffset", 0)));
    const size_t count = size_t(std::max(0, acc.Int("count", 0)));
    const int compType = acc.Int("componentType", 0);
    const std::string typeStr = acc.Str("type");

    int numComps = 1;
    if (typeStr == "VEC2") numComps = 2;
    else if (typeStr == "VEC3") numComps = 3;
    else if (typeStr == "VEC4") numComps = 4;
    else if (typeStr == "MAT4") numComps = 16;

    size_t compBytes = 4;
    if (compType == 5120 || compType == 5121) compBytes = 1;
    else if (compType == 5122 || compType == 5123) compBytes = 2;
    else if (compType == 5125 || compType == 5126) compBytes = 4;

    const size_t elemBytes = compBytes * size_t(numComps);
    const size_t stride = size_t(std::max<int>(int(elemBytes), bv.Int("byteStride", int(elemBytes))));

    if (bvOff + accOff > bin.size()) return false;
    if (count > 0 && bvOff + accOff + (count - 1) * stride + elemBytes > bin.size()) return false;
    (void)bvLen;

    out.data = bin.data() + bvOff + accOff;
    out.count = count;
    out.stride = stride;
    out.compType = compType;
    out.numComps = numComps;
    return true;
}

std::shared_ptr<SkinAsset> LoadGlbAsset(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        SKIN_LOG("Failed to open GLB: %s", path.c_str());
        return nullptr;
    }
    const size_t fileSize = size_t(file.tellg());
    if (fileSize < 28) return nullptr;
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> raw(fileSize);
    if (!file.read(reinterpret_cast<char*>(raw.data()), std::streamsize(fileSize))) return nullptr;

    if (ReadLE32(raw.data()) != 0x46546C67u || ReadLE32(raw.data() + 4) != 2u) {
        SKIN_LOG("Invalid GLB header: %s", path.c_str());
        return nullptr;
    }

    const uint8_t* jsonPtr = nullptr;
    size_t jsonLen = 0;
    std::vector<uint8_t> bin;

    size_t cursor = 12;
    while (cursor + 8 <= fileSize) {
        const uint32_t chunkLen = ReadLE32(raw.data() + cursor);
        const uint32_t chunkType = ReadLE32(raw.data() + cursor + 4);
        cursor += 8;
        if (cursor + chunkLen > fileSize) break;
        if (chunkType == 0x4E4F534Au) { // JSON
            jsonPtr = raw.data() + cursor;
            jsonLen = chunkLen;
        } else if (chunkType == 0x004E4942u) { // BIN
            bin.assign(raw.data() + cursor, raw.data() + cursor + chunkLen);
        }
        cursor += chunkLen;
    }

    if (!jsonPtr || bin.empty()) {
        SKIN_LOG("Missing JSON or BIN chunk in GLB: %s", path.c_str());
        return nullptr;
    }

    JsonValue root;
    JsonParser parser(reinterpret_cast<const char*>(jsonPtr), jsonLen);
    if (!parser.Parse(root)) {
        SKIN_LOG("JSON parse failed in GLB: %s", path.c_str());
        return nullptr;
    }

    auto asset = std::make_shared<SkinAsset>();
    asset->path = path;

    // 1. Decode embedded PNG textures
    const auto* images = root.Get("images");
    const auto* textures = root.Get("textures");
    const auto* bvs = root.Get("bufferViews");
    std::vector<int> imageToTex;
    if (images && bvs) {
        imageToTex.resize(images->arr.size(), -1);
        for (size_t i = 0; i < images->arr.size(); ++i) {
            const int bvIdx = images->arr[i].Int("bufferView");
            if (bvIdx < 0 || size_t(bvIdx) >= bvs->arr.size()) continue;
            const auto& bv = bvs->arr[bvIdx];
            const size_t off = size_t(std::max(0, bv.Int("byteOffset", 0)));
            const size_t len = size_t(std::max(0, bv.Int("byteLength", 0)));
            if (off + len > bin.size()) continue;
            SkinTextureCpu tex;
            if (DecodePngRGBA(bin.data() + off, len, tex.width, tex.height, tex.rgba)) {
                imageToTex[i] = int(asset->textures.size());
                asset->textures.push_back(std::move(tex));
            }
        }
    }

    // 2. Parse materials
    struct MatInfo {
        int texIndex = -1;
        float baseColor[4] = {1.f, 1.f, 1.f, 1.f};
        float alphaCutoff = 0.0f;
        bool doubleSided = true;
    };
    std::vector<MatInfo> mats;
    if (const auto* materials = root.Get("materials")) {
        for (const auto& m : materials->arr) {
            MatInfo mi{};
            mi.doubleSided = m.Bool("doubleSided", false);
            const std::string am = m.Str("alphaMode", "OPAQUE");
            if (am == "MASK") mi.alphaCutoff = m.Float("alphaCutoff", 0.5f);
            else if (am == "BLEND") mi.alphaCutoff = 0.25f;
            if (const auto* pbr = m.Get("pbrMetallicRoughness")) {
                if (const auto* bcf = pbr->Get("baseColorFactor"); bcf && bcf->arr.size() >= 4) {
                    for (int k = 0; k < 4; ++k) mi.baseColor[k] = float(bcf->arr[k].num);
                }
                if (const auto* bct = pbr->Get("baseColorTexture")) {
                    const int tIdx = bct->Int("index");
                    if (textures && tIdx >= 0 && size_t(tIdx) < textures->arr.size()) {
                        const int srcIdx = textures->arr[tIdx].Int("source");
                        if (srcIdx >= 0 && size_t(srcIdx) < imageToTex.size()) {
                            mi.texIndex = imageToTex[srcIdx];
                        }
                    }
                }
            }
            mats.push_back(mi);
        }
    }

    // 3. Parse skeleton (skin 0) and node hierarchy
    const auto* nodes = root.Get("nodes");
    const auto* skins = root.Get("skins");
    std::vector<int> nodeParent;
    std::vector<Mat34> nodeLocal;
    if (nodes) {
        const size_t nc = nodes->arr.size();
        nodeParent.assign(nc, -1);
        nodeLocal.resize(nc);
        for (size_t i = 0; i < nc; ++i) {
            const auto& n = nodes->arr[i];
            if (const auto* ch = n.Get("children")) {
                for (const auto& c : ch->arr) {
                    const int ci = int(c.num);
                    if (ci >= 0 && size_t(ci) < nc) nodeParent[ci] = int(i);
                }
            }
            if (const auto* mat = n.Get("matrix"); mat && mat->arr.size() == 16) {
                // glTF matrix is column-major
                Mat34 m{};
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 4; ++c)
                        m.m[r * 4 + c] = float(mat->arr[c * 4 + r].num);
                nodeLocal[i] = m;
            } else {
                Vec3 t{0, 0, 0}, s{1, 1, 1};
                float q[4] = {0, 0, 0, 1};
                if (const auto* tv = n.Get("translation"); tv && tv->arr.size() >= 3)
                    t = {float(tv->arr[0].num), float(tv->arr[1].num), float(tv->arr[2].num)};
                if (const auto* rv = n.Get("rotation"); rv && rv->arr.size() >= 4)
                    for (int k = 0; k < 4; ++k) q[k] = float(rv->arr[k].num);
                if (const auto* sv = n.Get("scale"); sv && sv->arr.size() >= 3)
                    s = {float(sv->arr[0].num), float(sv->arr[1].num), float(sv->arr[2].num)};
                nodeLocal[i] = Mat34FromTRS(t, q, s);
            }
        }
    }

    auto computeNodeGlobal = [&](int nodeIdx) -> Mat34 {
        std::vector<int> chain;
        int cur = nodeIdx;
        int guard = 0;
        while (cur >= 0 && size_t(cur) < nodeLocal.size() && guard++ < 256) {
            chain.push_back(cur);
            cur = nodeParent[cur];
        }
        Mat34 m{};
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            m = Mat34Mul(m, nodeLocal[*it]);
        }
        return m;
    };

    if (skins && !skins->arr.empty() && nodes) {
        const auto& skin = skins->arr[0];
        const auto* joints = skin.Get("joints");
        const int ibmAcc = skin.Int("inverseBindMatrices", -1);
        AccessorView ibmView{};
        const bool hasIbm = (ibmAcc >= 0) && ResolveAccessor(root, bin, ibmAcc, ibmView) && ibmView.compType == 5126 && ibmView.numComps == 16;

        if (joints) {
            const size_t jc = std::min<size_t>(joints->arr.size(), CustomSkins::kMaxSkinBones);
            std::unordered_map<int, int> nodeToJoint;
            for (size_t j = 0; j < jc; ++j) {
                nodeToJoint[int(joints->arr[j].num)] = int(j);
            }

            asset->bones.resize(jc);
            for (size_t j = 0; j < jc; ++j) {
                const int nIdx = int(joints->arr[j].num);
                SkinBone& b = asset->bones[j];
                if (nIdx >= 0 && size_t(nIdx) < nodes->arr.size()) {
                    b.name = nodes->arr[nIdx].Str("name");
                    int pNode = nodeParent[nIdx];
                    while (pNode >= 0) {
                        auto it = nodeToJoint.find(pNode);
                        if (it != nodeToJoint.end()) { b.parent = it->second; break; }
                        pNode = nodeParent[pNode];
                    }
                }
                Mat34 globalBind{};
                bool gotBind = false;
                if (hasIbm && j < ibmView.count) {
                    const uint8_t* ptr = ibmView.data + j * ibmView.stride;
                    Mat34 ibm{};
                    for (int r = 0; r < 3; ++r)
                        for (int c = 0; c < 4; ++c)
                            ibm.m[r * 4 + c] = ReadLEFloat(ptr + size_t(c * 4 + r) * 4u);
                    gotBind = Mat34Invert(ibm, globalBind);
                }
                if (!gotBind && nIdx >= 0 && size_t(nIdx) < nodeLocal.size()) {
                    globalBind = computeNodeGlobal(nIdx);
                }
                b.bindPos = {globalBind.m[3], globalBind.m[7], globalBind.m[11]};
                b.canonical = ClassifyGlbBoneName(b.name);
            }

            // Build parent-before-child topological order
            std::vector<uint8_t> visited(jc, 0);
            auto visit = [&](auto&& self, int idx) -> void {
                if (idx < 0 || size_t(idx) >= jc || visited[idx]) return;
                visited[idx] = 1;
                if (asset->bones[idx].parent >= 0) self(self, asset->bones[idx].parent);
                asset->topoOrder.push_back(idx);
            };
            for (size_t j = 0; j < jc; ++j) visit(visit, int(j));
        }
    }

    // 4. Parse all mesh primitives
    float minY = 1e9f, maxY = -1e9f;
    if (const auto* meshes = root.Get("meshes")) {
        for (const auto& mesh : meshes->arr) {
            const auto* prims = mesh.Get("primitives");
            if (!prims) continue;
            for (const auto& prim : prims->arr) {
                const auto* attrs = prim.Get("attributes");
                if (!attrs) continue;
                AccessorView posV{}, nrmV{}, uvV{}, jntV{}, wgtV{}, idxV{};
                if (!ResolveAccessor(root, bin, attrs->Int("POSITION"), posV)) continue;
                const bool hasNrm = ResolveAccessor(root, bin, attrs->Int("NORMAL"), nrmV);
                const bool hasUv = ResolveAccessor(root, bin, attrs->Int("TEXCOORD_0"), uvV);
                const bool hasJnt = ResolveAccessor(root, bin, attrs->Int("JOINTS_0"), jntV);
                const bool hasWgt = ResolveAccessor(root, bin, attrs->Int("WEIGHTS_0"), wgtV);
                const bool hasIdx = ResolveAccessor(root, bin, prim.Int("indices"), idxV);

                SkinPrimitiveCpu outPrim;
                outPrim.vertices.resize(posV.count);
                for (size_t v = 0; v < posV.count; ++v) {
                    SkinVertex sv{};
                    const uint8_t* pp = posV.data + v * posV.stride;
                    sv.px = ReadLEFloat(pp);
                    sv.py = ReadLEFloat(pp + 4);
                    sv.pz = ReadLEFloat(pp + 8);
                    minY = std::min(minY, sv.py);
                    maxY = std::max(maxY, sv.py);

                    if (hasNrm && v < nrmV.count) {
                        const uint8_t* np = nrmV.data + v * nrmV.stride;
                        sv.nx = ReadLEFloat(np);
                        sv.ny = ReadLEFloat(np + 4);
                        sv.nz = ReadLEFloat(np + 8);
                    } else {
                        sv.ny = 1.f;
                    }

                    if (hasUv && v < uvV.count) {
                        const uint8_t* up = uvV.data + v * uvV.stride;
                        sv.u = ReadLEFloat(up);
                        sv.v = ReadLEFloat(up + 4);
                    }

                    if (hasJnt && v < jntV.count) {
                        const uint8_t* jp = jntV.data + v * jntV.stride;
                        for (int k = 0; k < 4; ++k) {
                            uint32_t jid = (jntV.compType == 5123) ? ReadLE16(jp + k * 2) : jp[k];
                            sv.j[k] = uint8_t(std::min<uint32_t>(jid, CustomSkins::kMaxSkinBones - 1));
                        }
                    }
                    if (hasWgt && v < wgtV.count) {
                        const uint8_t* wp = wgtV.data + v * wgtV.stride;
                        float sum = 0.f;
                        for (int k = 0; k < 4; ++k) {
                            float w = 0.f;
                            if (wgtV.compType == 5126) w = ReadLEFloat(wp + k * 4);
                            else if (wgtV.compType == 5121) w = float(wp[k]) / 255.f;
                            else if (wgtV.compType == 5123) w = float(ReadLE16(wp + k * 2)) / 65535.f;
                            sv.w[k] = w;
                            sum += w;
                        }
                        if (sum > 1e-5f) {
                            for (int k = 0; k < 4; ++k) sv.w[k] /= sum;
                        } else {
                            sv.w[0] = 1.f;
                        }
                    } else {
                        sv.w[0] = 1.f;
                    }
                    outPrim.vertices[v] = sv;
                }

                if (hasIdx) {
                    outPrim.indices.resize(idxV.count);
                    for (size_t i = 0; i < idxV.count; ++i) {
                        const uint8_t* ip = idxV.data + i * idxV.stride;
                        if (idxV.compType == 5125) outPrim.indices[i] = ReadLE32(ip);
                        else if (idxV.compType == 5123) outPrim.indices[i] = ReadLE16(ip);
                        else outPrim.indices[i] = ip[0];
                    }
                } else {
                    outPrim.indices.resize(posV.count);
                    for (size_t i = 0; i < posV.count; ++i) outPrim.indices[i] = uint32_t(i);
                }

                const int matIdx = prim.Int("material", -1);
                if (matIdx >= 0 && size_t(matIdx) < mats.size()) {
                    const auto& mi = mats[matIdx];
                    outPrim.textureIndex = mi.texIndex;
                    std::memcpy(outPrim.baseColor, mi.baseColor, sizeof(mi.baseColor));
                    outPrim.alphaCutoff = mi.alphaCutoff;
                    outPrim.doubleSided = mi.doubleSided;
                }
                asset->primitives.push_back(std::move(outPrim));
            }
        }
    }

    if (asset->primitives.empty()) {
        SKIN_LOG("GLB has no primitives: %s", path.c_str());
        return nullptr;
    }

    // Normalize Y so feet sit cleanly at Y=0
    if (minY < 1e8f && maxY > minY + 1e-3f) {
        if (std::fabs(minY) > 1e-4f) {
            for (auto& p : asset->primitives)
                for (auto& v : p.vertices)
                    v.py -= minY;
            for (auto& b : asset->bones)
                b.bindPos.y -= minY;
            maxY -= minY;
            minY = 0.f;
        }
        asset->minY = minY;
        asset->maxY = maxY;
    }

    // Locate pelvis height and head joint in GLB
    asset->pelvisY = asset->maxY * 0.55f;
    int hipsBoneIdx = -1;
    int headBoneIdx = -1;
    for (size_t i = 0; i < asset->bones.size(); ++i) {
        if (asset->bones[i].canonical == CanonicalBone::Hips && hipsBoneIdx < 0) {
            hipsBoneIdx = int(i);
            asset->pelvisY = std::max(0.1f, asset->bones[i].bindPos.y);
        }
        if (asset->bones[i].canonical == CanonicalBone::Head && headBoneIdx < 0) {
            headBoneIdx = int(i);
        }
    }

    // Repair head/hair/hat primitives accidentally weighted 100% to root/pelvis (e.g. merged
    // SFM hair MDLs whose dropped hair bones fell back to joint 0 instead of bip_head).
    if (headBoneIdx >= 0 && asset->maxY > 0.1f) {
        const float headY = asset->bones[headBoneIdx].bindPos.y;
        const float hipsY = (hipsBoneIdx >= 0) ? asset->bones[hipsBoneIdx].bindPos.y : asset->pelvisY;
        if (headY - hipsY > asset->maxY * 0.15f) {
            const float headFloorY = headY - asset->maxY * 0.10f;
            for (size_t pi = 0; pi < asset->primitives.size(); ++pi) {
                auto& p = asset->primitives[pi];
                if (p.vertices.empty()) continue;
                float primMinY = 1e9f;
                bool allRootOrPelvis = true;
                for (const auto& v : p.vertices) {
                    primMinY = std::min(primMinY, v.py);
                    for (int k = 0; k < 4; ++k) {
                        if (v.w[k] > 0.01f && int(v.j[k]) != 0 && int(v.j[k]) != hipsBoneIdx) {
                            allRootOrPelvis = false;
                            break;
                        }
                    }
                    if (!allRootOrPelvis) break;
                }
                if (allRootOrPelvis && primMinY >= headFloorY) {
                    for (auto& v : p.vertices) {
                        v.j[0] = uint8_t(headBoneIdx);
                        v.j[1] = v.j[2] = v.j[3] = 0;
                        v.w[0] = 1.0f;
                        v.w[1] = v.w[2] = v.w[3] = 0.0f;
                    }
                    SKIN_LOG("Rebound head-height primitive[%zu] (%zu verts, minY=%.3f >= %.3f) from root/pelvis to Head joint %d ('%s')",
                             pi, p.vertices.size(), primMinY, headFloorY, headBoneIdx,
                             asset->bones[headBoneIdx].name.c_str());
                }
            }
        }
    }

    asset->fileStamp = ComputeFileStamp(path);
    asset->valid = true;
    SKIN_LOG("Loaded GLB '%s': %zu primitives, %zu textures, %zu bones, height=%.3f, pelvisY=%.3f",
             path.c_str(), asset->primitives.size(), asset->textures.size(), asset->bones.size(),
             asset->maxY, asset->pelvisY);
    return asset;
}

// ============================================================================
// MH3 Live ResMdl Skeleton Analyzer (Topology + Geometry + Name Hybrid)
// ============================================================================

struct Mh3BoneInfo {
    std::string name;
    uint32_t nodeAddr = 0;
    uint32_t mtxId = 0;
    int parent = -1;
    std::vector<int> children;
    Mat34 bind{};
    Mat3 bindRot{};
    Vec3 bindPos{};
};

struct Mh3SkeletonMap {
    uint32_t mdl0Addr = 0;
    std::vector<Mh3BoneInfo> bones;
    std::array<int, kCanonicalCount> canonicalToMh3{};
    float height = 145.5f;
    float pelvisY = 94.6f;
    float headY = 145.5f;
    float forwardZSign = 1.0f; // +1 if hunter faces +Z, -1 if -Z
    bool valid = false;

    Mh3SkeletonMap() { canonicalToMh3.fill(-1); }
};

Mh3SkeletonMap AnalyzeMh3Skeleton(uint32_t mdl0) {
    Mh3SkeletonMap out;
    out.mdl0Addr = mdl0;
    if (!InRam(mdl0) || !Memory::Contains(mdl0, 0x50) || Memory::Read32(mdl0) != 0x4D444C30u)
        return out;

    const uint32_t dicOff = Memory::Read32(mdl0 + 0x14);
    if (!dicOff || dicOff > 0x800000u) return out;
    const uint32_t dic = mdl0 + dicOff;
    if (!InRam(dic) || !Memory::Contains(dic, 24)) return out;
    const uint32_t count = Memory::Read32(dic + 4);
    if (count == 0 || count > 256) return out;

    std::unordered_map<uint32_t, int> addrToIdx;
    out.bones.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t entry = dic + 24u + i * 16u;
        if (!Memory::Contains(entry, 16)) return out;
        const int32_t dataOff = int32_t(Memory::Read32(entry + 12));
        const uint32_t node = dic + uint32_t(dataOff);
        if (!InRam(node) || !Memory::Contains(node, 0xD0)) continue;

        auto& b = out.bones[i];
        b.nodeAddr = node;
        addrToIdx[node] = int(i);
        const int32_t nameOff = int32_t(Memory::Read32(node + 0x08));
        if (nameOff != 0) b.name = ReadGuestCString(node + uint32_t(nameOff));
        b.mtxId = Memory::Read32(node + 0x10);

        // Read global bind matrix: invert invBind (+0xA0), fallback to modelMtx (+0x70)
        const Mat34 invBind = ReadGuestMat34(node + 0xA0);
        if (!Mat34Invert(invBind, b.bind)) {
            b.bind = ReadGuestMat34(node + 0x70);
        }
        b.bindRot = Mat3Orthonormalize(b.bind);
        b.bindPos = {b.bind.m[3], b.bind.m[7], b.bind.m[11]};
    }

    // Link parents & children
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t node = out.bones[i].nodeAddr;
        if (!node) continue;
        const int32_t parentOff = int32_t(Memory::Read32(node + 0x5C));
        if (parentOff != 0) {
            const uint32_t pAddr = node + uint32_t(parentOff);
            auto it = addrToIdx.find(pAddr);
            if (it != addrToIdx.end() && it->second != int(i)) {
                out.bones[i].parent = it->second;
                out.bones[it->second].children.push_back(int(i));
            }
        }
    }

    // Compute skeleton bounding height
    float minY = 1e9f, maxY = -1e9f;
    for (const auto& b : out.bones) {
        if (b.nodeAddr == 0) continue;
        minY = std::min(minY, b.bindPos.y);
        maxY = std::max(maxY, b.bindPos.y);
    }
    if (maxY <= minY + 1.0f) return out;
    out.height = maxY - minY;
    const float H = out.height;

    // 0. Exact MH3 hunter skeleton bone name matching (WST-00, BD-00, BD-01, NK-00, HD-00,
    //    AL-00..03, AR-00..03, LL-00..02, LR-00..02). Falls back to geometric classifier below
    //    for any missing bones.
    for (int i = 0; i < int(count); ++i) {
        const std::string& nm = out.bones[i].name;
        if (nm == "WST-00") out.canonicalToMh3[int(CanonicalBone::Hips)] = i;
        else if (nm == "BD-00") {
            out.canonicalToMh3[int(CanonicalBone::Spine)] = i;
            out.canonicalToMh3[int(CanonicalBone::Spine1)] = i;
        } else if (nm == "BD-01") {
            out.canonicalToMh3[int(CanonicalBone::Spine2)] = i;
            out.canonicalToMh3[int(CanonicalBone::Chest)] = i;
        } else if (nm == "NK-00") out.canonicalToMh3[int(CanonicalBone::Neck)] = i;
        else if (nm == "HD-00") out.canonicalToMh3[int(CanonicalBone::Head)] = i;
        else if (nm == "AL-00") out.canonicalToMh3[int(CanonicalBone::ShoulderL)] = i;
        else if (nm == "AL-01") out.canonicalToMh3[int(CanonicalBone::UpperArmL)] = i;
        else if (nm == "AL-02") out.canonicalToMh3[int(CanonicalBone::LowerArmL)] = i;
        else if (nm == "AL-03") out.canonicalToMh3[int(CanonicalBone::HandL)] = i;
        else if (nm == "AR-00") out.canonicalToMh3[int(CanonicalBone::ShoulderR)] = i;
        else if (nm == "AR-01") out.canonicalToMh3[int(CanonicalBone::UpperArmR)] = i;
        else if (nm == "AR-02") out.canonicalToMh3[int(CanonicalBone::LowerArmR)] = i;
        else if (nm == "AR-03") out.canonicalToMh3[int(CanonicalBone::HandR)] = i;
        else if (nm == "LL-00") out.canonicalToMh3[int(CanonicalBone::UpperLegL)] = i;
        else if (nm == "LL-01") out.canonicalToMh3[int(CanonicalBone::LowerLegL)] = i;
        else if (nm == "LL-02") out.canonicalToMh3[int(CanonicalBone::FootL)] = i;
        else if (nm == "LL-03") out.canonicalToMh3[int(CanonicalBone::ToeL)] = i;
        else if (nm == "LR-00") out.canonicalToMh3[int(CanonicalBone::UpperLegR)] = i;
        else if (nm == "LR-01") out.canonicalToMh3[int(CanonicalBone::LowerLegR)] = i;
        else if (nm == "LR-02") out.canonicalToMh3[int(CanonicalBone::FootR)] = i;
        else if (nm == "LR-03") out.canonicalToMh3[int(CanonicalBone::ToeR)] = i;
    }

    const bool hasExactMh3Rig =
        out.canonicalToMh3[int(CanonicalBone::Hips)] >= 0 &&
        out.canonicalToMh3[int(CanonicalBone::Spine)] >= 0 &&
        out.canonicalToMh3[int(CanonicalBone::Head)] >= 0 &&
        out.canonicalToMh3[int(CanonicalBone::UpperArmL)] >= 0 &&
        out.canonicalToMh3[int(CanonicalBone::UpperLegL)] >= 0;

    int pelvis = out.canonicalToMh3[int(CanonicalBone::Hips)];
    if (!hasExactMh3Rig) {
        // 1. Geometric fallback: Find Pelvis / Hips: midline bone at ~40-65% height that branches to spine/legs
        pelvis = -1;
        float bestPelvisScore = -1e9f;
        for (int i = 0; i < int(count); ++i) {
            const auto& b = out.bones[i];
            const float ny = (b.bindPos.y - minY) / H;
            if (ny < 0.30f || ny > 0.72f) continue;
            if (std::fabs(b.bindPos.x) > H * 0.08f) continue;
            int downOrLat = 0, upChild = 0;
            for (int c : b.children) {
                const float dy = out.bones[c].bindPos.y - b.bindPos.y;
                const float dx = std::fabs(out.bones[c].bindPos.x - b.bindPos.x);
                if (dy > H * 0.02f) ++upChild;
                if (dy < -H * 0.01f || dx > H * 0.02f) ++downOrLat;
            }
            float score = float(b.children.size()) * 2.0f + float(downOrLat) * 4.0f + float(upChild) * 3.0f - std::fabs(ny - 0.54f) * 10.0f;
            if (score > bestPelvisScore) {
                bestPelvisScore = score;
                pelvis = i;
            }
        }
        if (pelvis < 0) pelvis = (count > 1) ? 1 : 0;
        out.canonicalToMh3[int(CanonicalBone::Hips)] = pelvis;
    }
    out.pelvisY = std::max(10.f, out.bones[pelvis].bindPos.y - minY);

    // Helper: collect all descendants of a bone
    auto collectDescendants = [&](int rootIdx) {
        std::vector<int> list;
        std::vector<int> stack;
        stack.push_back(rootIdx);
        while (!stack.empty()) {
            int cur = stack.back();
            stack.pop_back();
            for (int c : out.bones[cur].children) {
                list.push_back(c);
                stack.push_back(c);
            }
        }
        return list;
    };

    // Detect hunter forward facing direction (+Z or -Z) from feet/toes (lowest bones)
    float footZSum = 0.f;
    int footZCount = 0;
    for (int i = 0; i < int(count); ++i) {
        const auto& b = out.bones[i];
        const float ny = (b.bindPos.y - minY) / H;
        if (ny < 0.12f && b.parent >= 0) {
            const float dz = b.bindPos.z - out.bones[b.parent].bindPos.z;
            if (std::fabs(dz) > H * 0.02f) {
                footZSum += dz;
                ++footZCount;
            }
        }
    }
    out.forwardZSign = (footZCount > 0 && footZSum < 0.f) ? -1.0f : 1.0f;
    // In right-handed Y-up: Left = Up x Forward = (0,1,0) x (0,0,forwardZSign) = (+forwardZSign, 0, 0)
    const float leftXSign = out.forwardZSign;

    // 2. Spine -> Chest -> Neck -> Head chain (only if not already matched by exact MH3 names)
    int headIdx = -1;
    float bestHeadY = -1e9f;
    if (!hasExactMh3Rig) {
    for (int i = 0; i < int(count); ++i) {
        const auto& b = out.bones[i];
        if (std::fabs(b.bindPos.x) > H * 0.08f) continue;
        if (b.bindPos.y > bestHeadY) {
            bestHeadY = b.bindPos.y;
            headIdx = i;
        }
    }
    if (headIdx >= 0 && headIdx != pelvis) {
        // Walk from Head back down to Pelvis to get exact torso chain!
        std::vector<int> chain;
        int cur = headIdx;
        int guard = 0;
        while (cur >= 0 && cur != pelvis && guard++ < 64) {
            chain.push_back(cur);
            cur = out.bones[cur].parent;
        }
        std::reverse(chain.begin(), chain.end()); // [Spine, ..., Chest, Neck, Head]
        if (!chain.empty()) {
            out.canonicalToMh3[int(CanonicalBone::Head)] = chain.back();
            if (chain.size() >= 2) {
                // Check if second-to-last is Neck (above ~76% height)
                const float neckNy = (out.bones[chain[chain.size() - 2]].bindPos.y - minY) / H;
                if (neckNy > 0.72f) {
                    out.canonicalToMh3[int(CanonicalBone::Neck)] = chain[chain.size() - 2];
                }
            }
            // Remaining torso bones before Neck/Head
            std::vector<int> torso;
            for (int bIdx : chain) {
                if (bIdx == out.canonicalToMh3[int(CanonicalBone::Head)] ||
                    bIdx == out.canonicalToMh3[int(CanonicalBone::Neck)])
                    continue;
                torso.push_back(bIdx);
            }
            if (torso.size() == 1) {
                out.canonicalToMh3[int(CanonicalBone::Spine)] = torso[0];
                out.canonicalToMh3[int(CanonicalBone::Spine1)] = torso[0];
                out.canonicalToMh3[int(CanonicalBone::Spine2)] = torso[0];
                out.canonicalToMh3[int(CanonicalBone::Chest)] = torso[0];
            } else if (torso.size() == 2) {
                out.canonicalToMh3[int(CanonicalBone::Spine)] = torso[0];
                out.canonicalToMh3[int(CanonicalBone::Spine1)] = torso[0];
                out.canonicalToMh3[int(CanonicalBone::Spine2)] = torso[1];
                out.canonicalToMh3[int(CanonicalBone::Chest)] = torso[1];
            } else if (torso.size() == 3) {
                out.canonicalToMh3[int(CanonicalBone::Spine)] = torso[0];
                out.canonicalToMh3[int(CanonicalBone::Spine1)] = torso[1];
                out.canonicalToMh3[int(CanonicalBone::Spine2)] = torso[2];
                out.canonicalToMh3[int(CanonicalBone::Chest)] = torso[2];
            } else if (torso.size() >= 4) {
                out.canonicalToMh3[int(CanonicalBone::Spine)] = torso[0];
                out.canonicalToMh3[int(CanonicalBone::Spine1)] = torso[1];
                out.canonicalToMh3[int(CanonicalBone::Spine2)] = torso[torso.size() - 2];
                out.canonicalToMh3[int(CanonicalBone::Chest)] = torso.back();
            }
        }
    }

    // 3. Classify Arm Chains (Left & Right)
    // Find bones with Y >= 60% H and large lateral reach |X| > 0.22 * H (hands/wrists!)
    auto classifyArm = [&](bool isLeft) {
        const float sideSign = isLeft ? leftXSign : -leftXSign;
        int bestTip = -1;
        float bestReach = 0.f;
        for (int i = 0; i < int(count); ++i) {
            const auto& b = out.bones[i];
            const float ny = (b.bindPos.y - minY) / H;
            const float sx = b.bindPos.x * sideSign;
            if (ny < 0.45f || sx < H * 0.16f) continue;
            // Prefer bones with small/medium child count (avoid weapon dummy far away if > 0.65*H)
            if (sx > H * 0.65f) continue;
            // Check distance along chain from torso
            if (sx > bestReach) {
                bestReach = sx;
                bestTip = i;
            }
        }
        if (bestTip < 0) return;

        // Walk back from bestTip to the midline torso bone (|X| < 0.04 * H)
        std::vector<int> chain;
        int cur = bestTip;
        int guard = 0;
        while (cur >= 0 && guard++ < 32) {
            const float sx = out.bones[cur].bindPos.x * sideSign;
            if (sx < H * 0.03f && !chain.empty()) break;
            chain.push_back(cur);
            cur = out.bones[cur].parent;
        }
        std::reverse(chain.begin(), chain.end()); // shoulder -> upperarm -> lowerarm -> hand -> (fingers)

        // Trim finger tips at end if chain has > 4 bones (fingers are tiny segments near the tip)
        while (chain.size() > 4) {
            // Check if second-to-last already has multiple children (wrist branching into fingers) or last segment is tiny
            const int last = chain.back();
            const int prev = chain[chain.size() - 2];
            const float seg = Length(out.bones[last].bindPos - out.bones[prev].bindPos);
            if (seg < H * 0.09f || out.bones[prev].children.size() >= 2) {
                chain.pop_back();
            } else {
                break;
            }
        }
        // Also strip duplicate zero-length helper nodes
        std::vector<int> clean;
        for (int idx : chain) {
            if (!clean.empty() && Length(out.bones[idx].bindPos - out.bones[clean.back()].bindPos) < H * 0.015f)
                continue;
            clean.push_back(idx);
        }

        const auto cSh = isLeft ? CanonicalBone::ShoulderL : CanonicalBone::ShoulderR;
        const auto cUa = isLeft ? CanonicalBone::UpperArmL : CanonicalBone::UpperArmR;
        const auto cLa = isLeft ? CanonicalBone::LowerArmL : CanonicalBone::LowerArmR;
        const auto cHa = isLeft ? CanonicalBone::HandL     : CanonicalBone::HandR;

        if (clean.size() >= 4) {
            out.canonicalToMh3[int(cSh)] = clean[0];
            out.canonicalToMh3[int(cUa)] = clean[1];
            out.canonicalToMh3[int(cLa)] = clean[2];
            out.canonicalToMh3[int(cHa)] = clean[3];
        } else if (clean.size() == 3) {
            out.canonicalToMh3[int(cUa)] = clean[0];
            out.canonicalToMh3[int(cLa)] = clean[1];
            out.canonicalToMh3[int(cHa)] = clean[2];
        } else if (clean.size() == 2) {
            out.canonicalToMh3[int(cUa)] = clean[0];
            out.canonicalToMh3[int(cLa)] = clean[1];
        }
    };
    classifyArm(true);
    classifyArm(false);

    // 4. Classify Leg Chains (Left & Right)
    auto classifyLeg = [&](bool isLeft) {
        const float sideSign = isLeft ? leftXSign : -leftXSign;
        // Find lowest bone on this side (foot or toe, Y < 20% H)
        int bestLow = -1;
        float bestY = 1e9f;
        for (int i = 0; i < int(count); ++i) {
            const auto& b = out.bones[i];
            const float ny = (b.bindPos.y - minY) / H;
            const float sx = b.bindPos.x * sideSign;
            if (ny > 0.25f || sx < H * 0.02f || sx > H * 0.25f) continue;
            if (b.bindPos.y < bestY) {
                bestY = b.bindPos.y;
                bestLow = i;
            }
        }
        if (bestLow < 0) return;

        // Walk up to pelvis
        std::vector<int> chain;
        int cur = bestLow;
        int guard = 0;
        while (cur >= 0 && cur != pelvis && guard++ < 32) {
            const float sx = out.bones[cur].bindPos.x * sideSign;
            if (sx < H * 0.015f && !chain.empty()) break;
            chain.push_back(cur);
            cur = out.bones[cur].parent;
        }
        std::reverse(chain.begin(), chain.end()); // hip -> knee -> foot -> (toe)

        // Strip near-duplicate nodes
        std::vector<int> clean;
        for (int idx : chain) {
            if (!clean.empty() && Length(out.bones[idx].bindPos - out.bones[clean.back()].bindPos) < H * 0.015f)
                continue;
            clean.push_back(idx);
        }

        const auto cUl = isLeft ? CanonicalBone::UpperLegL : CanonicalBone::UpperLegR;
        const auto cLl = isLeft ? CanonicalBone::LowerLegL : CanonicalBone::LowerLegR;
        const auto cFt = isLeft ? CanonicalBone::FootL     : CanonicalBone::FootR;
        const auto cTo = isLeft ? CanonicalBone::ToeL      : CanonicalBone::ToeR;

        if (clean.size() >= 4) {
            out.canonicalToMh3[int(cUl)] = clean[0];
            out.canonicalToMh3[int(cLl)] = clean[1];
            out.canonicalToMh3[int(cFt)] = clean[2];
            out.canonicalToMh3[int(cTo)] = clean[3];
        } else if (clean.size() == 3) {
            out.canonicalToMh3[int(cUl)] = clean[0];
            out.canonicalToMh3[int(cLl)] = clean[1];
            out.canonicalToMh3[int(cFt)] = clean[2];
        } else if (clean.size() == 2) {
            out.canonicalToMh3[int(cUl)] = clean[0];
            out.canonicalToMh3[int(cLl)] = clean[1];
        }
    };
    classifyLeg(true);
    classifyLeg(false);
    } // end if (!hasExactMh3Rig)

    // Fallback spine/chest if anything wasn't filled
    if (out.canonicalToMh3[int(CanonicalBone::Spine)] < 0)
        out.canonicalToMh3[int(CanonicalBone::Spine)] = pelvis;
    if (out.canonicalToMh3[int(CanonicalBone::Chest)] < 0)
        out.canonicalToMh3[int(CanonicalBone::Chest)] = out.canonicalToMh3[int(CanonicalBone::Spine)];

    const int mh3Head = out.canonicalToMh3[int(CanonicalBone::Head)];
    out.headY = (mh3Head >= 0 && mh3Head < int(count))
                    ? std::max(out.pelvisY + 10.f, out.bones[mh3Head].bindPos.y - minY)
                    : out.height;

    out.valid = true;

    SKIN_LOG("Classified MH3 skeleton (mdl0=0x%08X, %u bones, H=%.1f, pelvisY=%.1f, fwdZ=%.0f):",
             mdl0, count, out.height, out.pelvisY, out.forwardZSign);
    static const char* kCanonNames[kCanonicalCount] = {
        "Hips", "Spine", "Spine1", "Spine2", "Chest", "Neck", "Head",
        "ShoulderL", "UpperArmL", "LowerArmL", "HandL",
        "ShoulderR", "UpperArmR", "LowerArmR", "HandR",
        "UpperLegL", "LowerLegL", "FootL", "ToeL",
        "UpperLegR", "LowerLegR", "FootR", "ToeR"
    };
    for (int k = 0; k < kCanonicalCount; ++k) {
        int b = out.canonicalToMh3[k];
        if (b >= 0) {
            const auto& bi = out.bones[b];
            SKIN_LOG("  %-10s -> [%2d] '%s' mtx=%u pos=(%.1f, %.1f, %.1f)",
                     kCanonNames[k], b, bi.name.c_str(), bi.mtxId,
                     bi.bindPos.x, bi.bindPos.y, bi.bindPos.z);
        }
    }
    return out;
}

// ============================================================================
// Retargeting Pair Binding (GLB <-> MH3 Skeleton)
// ============================================================================

struct RetargetPlan {
    uint32_t mdl0Addr = 0;
    std::string skinPath;
    uint64_t fileStamp = 0;
    float scale = 100.f;
    float pelvisOffsetY = 0.f; // local up-axis offset keeping boots grounded when scaled to MH3 head height
    float yawFlip = 1.0f;      // +1 if both face +Z, -1 if 180 deg Y flip needed
    int glbPelvisIdx = -1;
    std::vector<int> glbToMh3;      // GLB joint -> MH3 bone index (-1 if unmapped)
    std::vector<Mat3> restAlign;    // Rest-pose alignment rotation (A-pose -> T-pose)
    std::vector<Vec3> scaledBind;   // GLB bindPos scaled & yaw-aligned to MH3 character space
};

CanonicalBone PrimaryChildCanonical(CanonicalBone b) {
    switch (b) {
    case CanonicalBone::UpperArmL: return CanonicalBone::LowerArmL;
    case CanonicalBone::LowerArmL: return CanonicalBone::HandL;
    case CanonicalBone::UpperArmR: return CanonicalBone::LowerArmR;
    case CanonicalBone::LowerArmR: return CanonicalBone::HandR;
    case CanonicalBone::UpperLegL: return CanonicalBone::LowerLegL;
    case CanonicalBone::LowerLegL: return CanonicalBone::FootL;
    case CanonicalBone::FootL:     return CanonicalBone::ToeL;
    case CanonicalBone::UpperLegR: return CanonicalBone::LowerLegR;
    case CanonicalBone::LowerLegR: return CanonicalBone::FootR;
    case CanonicalBone::FootR:     return CanonicalBone::ToeR;
    default: return CanonicalBone::None;
    }
}

RetargetPlan BuildRetargetPlan(const SkinAsset& skin, const Mh3SkeletonMap& mh3) {
    RetargetPlan plan;
    plan.mdl0Addr = mh3.mdl0Addr;
    plan.skinPath = skin.path;
    plan.fileStamp = skin.fileStamp;
    plan.yawFlip = mh3.forwardZSign; // GLB is +Z forward; if MH3 is -Z forward, flip X and Z (180 deg around Y)

    const size_t n = skin.bones.size();
    plan.glbToMh3.assign(n, -1);
    plan.restAlign.assign(n, Mat3Identity());
    plan.scaledBind.resize(n);

    // Resolve effective canonical bone per joint, rejecting any misnamed L/R limb bone whose
    // bind position is clearly on the opposite side of the body (e.g. Catwoman's 'r_shoulderbicep'
    // on the left arm), and promoting Clavicle -> Shoulder chains (Overwatch/Blender).
    auto isLeftCanon = [](CanonicalBone cb) {
        return cb == CanonicalBone::ShoulderL || cb == CanonicalBone::UpperArmL ||
               cb == CanonicalBone::LowerArmL || cb == CanonicalBone::HandL ||
               cb == CanonicalBone::UpperLegL || cb == CanonicalBone::LowerLegL ||
               cb == CanonicalBone::FootL     || cb == CanonicalBone::ToeL;
    };
    auto isRightCanon = [](CanonicalBone cb) {
        return cb == CanonicalBone::ShoulderR || cb == CanonicalBone::UpperArmR ||
               cb == CanonicalBone::LowerArmR || cb == CanonicalBone::HandR ||
               cb == CanonicalBone::UpperLegR || cb == CanonicalBone::LowerLegR ||
               cb == CanonicalBone::FootR     || cb == CanonicalBone::ToeR;
    };
    const float sideEps = std::max(0.02f, skin.maxY * 0.02f);

    std::vector<CanonicalBone> effCanon(n);
    bool hasUpperArmL = false, hasUpperArmR = false;
    for (size_t i = 0; i < n; ++i) {
        CanonicalBone cb = skin.bones[i].canonical;
        const float bx = skin.bones[i].bindPos.x;
        if ((isLeftCanon(cb) && bx < -sideEps) || (isRightCanon(cb) && bx > sideEps)) {
            SKIN_LOG("Ignoring side-mismatched bone [%zu] '%s' (bindX=%.3f)", i, skin.bones[i].name.c_str(), bx);
            cb = CanonicalBone::None;
        }
        effCanon[i] = cb;
        if (effCanon[i] == CanonicalBone::UpperArmL) hasUpperArmL = true;
        if (effCanon[i] == CanonicalBone::UpperArmR) hasUpperArmR = true;
    }
    if (!hasUpperArmL) {
        for (size_t i = 0; i < n; ++i) {
            const int p = skin.bones[i].parent;
            if (effCanon[i] == CanonicalBone::ShoulderL && p >= 0 && effCanon[p] == CanonicalBone::ShoulderL) {
                effCanon[i] = CanonicalBone::UpperArmL;
                hasUpperArmL = true;
                break;
            }
        }
    }
    if (!hasUpperArmR) {
        for (size_t i = 0; i < n; ++i) {
            const int p = skin.bones[i].parent;
            if (effCanon[i] == CanonicalBone::ShoulderR && p >= 0 && effCanon[p] == CanonicalBone::ShoulderR) {
                effCanon[i] = CanonicalBone::UpperArmR;
                hasUpperArmR = true;
                break;
            }
        }
    }

    // Build child count per joint so real chain bones win over leaf helper bones (e.g. b_L_Elbow vs bip_lowerArm_L)
    std::vector<int> childCount(n, 0);
    for (size_t i = 0; i < n; ++i) {
        if (skin.bones[i].parent >= 0 && size_t(skin.bones[i].parent) < n) {
            ++childCount[skin.bones[i].parent];
        }
    }

    std::array<int, kCanonicalCount> canonicalToGlb{};
    canonicalToGlb.fill(-1);

    for (size_t i = 0; i < n; ++i) {
        const CanonicalBone cb = effCanon[i];
        if (cb != CanonicalBone::None) {
            const int prev = canonicalToGlb[int(cb)];
            if (prev < 0 || (childCount[prev] == 0 && childCount[i] > 0)) {
                canonicalToGlb[int(cb)] = int(i);
            }
            int mh3Idx = mh3.canonicalToMh3[int(cb)];
            // Fallbacks for missing intermediate spine/shoulder/toe bones
            if (mh3Idx < 0) {
                if (cb == CanonicalBone::Spine1 || cb == CanonicalBone::Spine2)
                    mh3Idx = mh3.canonicalToMh3[int(CanonicalBone::Spine)];
                else if (cb == CanonicalBone::Chest)
                    mh3Idx = mh3.canonicalToMh3[int(CanonicalBone::Spine)];
                else if (cb == CanonicalBone::Neck)
                    mh3Idx = mh3.canonicalToMh3[int(CanonicalBone::Head)];
                else if (cb == CanonicalBone::ShoulderL || cb == CanonicalBone::ShoulderR)
                    mh3Idx = mh3.canonicalToMh3[int(CanonicalBone::Chest)];
            }
            plan.glbToMh3[i] = mh3Idx;
            if (cb == CanonicalBone::Hips && plan.glbPelvisIdx < 0) plan.glbPelvisIdx = int(i);
        }
    }

    // Exact anatomical height matching against the vanilla MH3 hunter:
    // MH3's lowest skeleton bone is LL-02 (ankle), which sits ~7.1 cm above the floor in
    // standing animations (co_0001 COG.Y = 101.7 cm vs WST-00 - LL-02 = 94.6 cm).
    // Matching floor-to-Head-bone height ignores spiky hair, hats, wings, and high-waisted
    // pelvis placement so every skin matches the vanilla hunter's real size (~175 cm).
    constexpr float kMh3FootSoleY = 7.1f;
    const float mh3PelvisFloorY = mh3.pelvisY + kMh3FootSoleY;
    const float mh3HeadFloorY = ((mh3.headY > mh3.pelvisY + 10.f) ? mh3.headY : mh3.height) + kMh3FootSoleY;
    const float fallbackHeightScale = (mh3HeadFloorY / 0.865f) / std::max(0.1f, skin.maxY);

    const int glbHeadIdx = canonicalToGlb[int(CanonicalBone::Head)];
    if (glbHeadIdx >= 0 && skin.bones[glbHeadIdx].bindPos.y > skin.maxY * 0.45f) {
        const float headScale = mh3HeadFloorY / skin.bones[glbHeadIdx].bindPos.y;
        plan.scale = std::clamp(headScale, fallbackHeightScale * 0.82f, fallbackHeightScale * 1.28f);
    } else {
        plan.scale = fallbackHeightScale;
    }

    for (size_t i = 0; i < n; ++i) {
        const Vec3 bp = skin.bones[i].bindPos;
        plan.scaledBind[i] = {bp.x * plan.scale * plan.yawFlip, bp.y * plan.scale, bp.z * plan.scale * plan.yawFlip};
    }

    // Keep feet planted cleanly on the floor regardless of whether the skin's pelvis bone sits
    // low (SFM/crotch) or high (DMC4/navel) relative to MH3's WST-00.
    const float glbPelvisFloorY = (plan.glbPelvisIdx >= 0 && size_t(plan.glbPelvisIdx) < n)
                                      ? plan.scaledBind[plan.glbPelvisIdx].y
                                      : (skin.pelvisY * plan.scale);
    plan.pelvisOffsetY = std::clamp(glbPelvisFloorY - mh3PelvisFloorY, -18.0f, 18.0f);

    // Compute exact rest-pose directional alignment (fixes A-pose <-> T-pose automatically!)
    for (size_t i = 0; i < n; ++i) {
        const CanonicalBone cb = effCanon[i];
        const CanonicalBone childCb = PrimaryChildCanonical(cb);
        if (childCb == CanonicalBone::None) continue;
        const int glbChild = canonicalToGlb[int(childCb)];
        const int mh3Parent = plan.glbToMh3[i];
        const int mh3Child = mh3.canonicalToMh3[int(childCb)];
        if (glbChild >= 0 && mh3Parent >= 0 && mh3Child >= 0 && mh3Parent != mh3Child) {
            const Vec3 vGlb = Normalize(plan.scaledBind[glbChild] - plan.scaledBind[i]);
            const Vec3 vMh3 = Normalize(mh3.bones[mh3Child].bindPos - mh3.bones[mh3Parent].bindPos);
            if (Length(vGlb) > 0.5f && Length(vMh3) > 0.5f) {
                plan.restAlign[i] = Mat3FromTo(vGlb, vMh3);
            }
        }
    }

    // Hands inherit wrist/forearm rest alignment so palms match weapon grip naturally
    auto copyAlign = [&](CanonicalBone dst, CanonicalBone src) {
        int di = canonicalToGlb[int(dst)];
        int si = canonicalToGlb[int(src)];
        if (di >= 0 && si >= 0) plan.restAlign[di] = plan.restAlign[si];
    };
    copyAlign(CanonicalBone::HandL, CanonicalBone::LowerArmL);
    copyAlign(CanonicalBone::HandR, CanonicalBone::LowerArmR);
    copyAlign(CanonicalBone::ToeL, CanonicalBone::FootL);
    copyAlign(CanonicalBone::ToeR, CanonicalBone::FootR);

    SKIN_LOG("Built retarget plan: scale=%.2f, pelvisOffsetY=%+.1f, yawFlip=%.0f, pelvisIdx=%d",
             plan.scale, plan.pelvisOffsetY, plan.yawFlip, plan.glbPelvisIdx);
    return plan;
}

// ============================================================================
// Global State (Config, Loaded Skins, Per-Frame Camera & Dedup Cache)
// ============================================================================

std::mutex g_stateMutex;
std::string g_activeSkinId;
std::string g_activeSkinPath;
std::atomic<bool> g_hasActiveSkin{false};
std::shared_ptr<SkinAsset> g_loadedSkin;

// Skeleton & retarget cache (game/draw thread)
std::mutex g_skeletonMutex;
Mh3SkeletonMap g_cachedMh3Skel;
RetargetPlan g_cachedPlan;
uint32_t g_localHunterBodyScnMdl = 0;

// Camera view matrix cache indexed by worldMtxAddr (ScnMdl + 0xEC)
struct CachedCamera {
    Mat34 view{};
    uint64_t hash = 0;
};
std::unordered_map<uint32_t, CachedCamera> g_worldToCamera;
std::vector<uint64_t> g_drawnViewsThisFrame;

uint64_t HashCamera(const Mat34& m, uint32_t bodyScnMdl) {
    uint64_t h = uint64_t(bodyScnMdl) * 1469598103934665603ULL;
    for (int i = 0; i < 12; ++i) {
        // Quantize lightly so identical view passes match
        const int32_t q = int32_t(std::lround(m.m[i] * 100.0f));
        h ^= uint64_t(uint32_t(q));
        h *= 1099511628211ULL;
    }
    return h;
}

std::vector<std::string> GetCandidateSkinDirs() {
    std::vector<std::string> dirs;
#if defined(__ANDROID__) || defined(ANDROID)
    dirs.push_back("/storage/emulated/0/MH3/mods/skins");
    dirs.push_back("/sdcard/MH3/mods/skins");
#else
    if (const char* userDir = std::getenv("MH3_USER_DIR"); userDir && userDir[0] != '\0') {
        std::string p(userDir);
        while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.pop_back();
        dirs.push_back(p + "/mods/skins");
    }
#if defined(_WIN32)
    char exePath[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        std::filesystem::path ep(exePath);
        dirs.push_back((ep.parent_path() / "mods" / "skins").string());
    }
#else
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        dirs.push_back(std::string(home) + "/.local/share/Project-Moga/mods/skins");
    }
#endif
    dirs.push_back("mods/skins");
#endif
    // Deduplicate
    std::vector<std::string> unique;
    for (const auto& d : dirs) {
        if (std::find(unique.begin(), unique.end(), d) == unique.end())
            unique.push_back(d);
    }
    return unique;
}

std::string MakeDisplayName(const std::string& filename) {
    std::string stem = std::filesystem::path(filename).stem().string();
    for (char& c : stem) {
        if (c == '_' || c == '-') c = ' ';
    }
    return stem.empty() ? filename : stem;
}

std::string ResolveSkinPathLocked(const std::string& skinId) {
    if (skinId.empty()) return {};
    for (const auto& dir : GetCandidateSkinDirs()) {
        std::error_code ec;
        std::filesystem::path p = std::filesystem::path(dir) / skinId;
        if (std::filesystem::is_regular_file(p, ec)) return p.string();
        std::filesystem::path p2 = std::filesystem::path(dir) / (skinId + ".glb");
        if (std::filesystem::is_regular_file(p2, ec)) return p2.string();
    }
    return {};
}

// ============================================================================
// GLES 3.00 Render Thread Pipeline
// ============================================================================

struct GlRendererState {
    GLuint program = 0;
    GLuint boneUbo = 0;
    GLuint whiteTex = 0;
    GLint locProj = -1;
    GLint locBaseColor = -1;
    GLint locAlphaCutoff = -1;
    GLint locLightDir = -1;
    GLint locLightColor = -1;
    GLint locAmbientColor = -1;
    GLint locAlbedo = -1;
    std::unordered_map<std::string, SkinGpuAsset> gpuAssets;
};

GlRendererState g_gl;

constexpr const char* kSkinVertexShader = R"GLSL(#version 300 es
precision highp float;
precision highp int;

layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_nrm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_joints;
layout(location = 4) in vec4 a_weights;

layout(std140) uniform SkinBones {
    vec4 rows[384];
} u_bones;

uniform mat4 u_proj;

out vec3 v_viewPos;
out vec3 v_viewNrm;
out vec2 v_uv;

void main() {
    ivec4 j = clamp(ivec4(a_joints + 0.5), ivec4(0), ivec4(127)) * 3;
    vec4 w = a_weights;
    float wsum = w.x + w.y + w.z + w.w;
    if (wsum > 1e-5) {
        w /= wsum;
    } else {
        w = vec4(1.0, 0.0, 0.0, 0.0);
    }

    vec4 m0 = w.x * u_bones.rows[j.x]     + w.y * u_bones.rows[j.y]     + w.z * u_bones.rows[j.z]     + w.w * u_bones.rows[j.w];
    vec4 m1 = w.x * u_bones.rows[j.x + 1] + w.y * u_bones.rows[j.y + 1] + w.z * u_bones.rows[j.z + 1] + w.w * u_bones.rows[j.w + 1];
    vec4 m2 = w.x * u_bones.rows[j.x + 2] + w.y * u_bones.rows[j.y + 2] + w.z * u_bones.rows[j.z + 2] + w.w * u_bones.rows[j.w + 2];

    vec4 p = vec4(a_pos, 1.0);
    vec3 viewPos = vec3(dot(p, m0), dot(p, m1), dot(p, m2));

    vec3 nrm = vec3(dot(a_nrm, m0.xyz), dot(a_nrm, m1.xyz), dot(a_nrm, m2.xyz));
    float nl = length(nrm);
    v_viewNrm = nl > 1e-5 ? (nrm / nl) : vec3(0.0, 1.0, 0.0);
    v_viewPos = viewPos;
    v_uv = a_uv;

    // Row-major projection multiplication matching MH3's native_shader_source.cpp
    // u_proj already has row 2 converted from Wii GX [-w, 0] into GL Reversed-Z [-w, +w].
    vec4 projected = vec4(viewPos, 1.0) * u_proj;
    gl_Position = vec4(projected.x, -projected.y, projected.z, projected.w);
}
)GLSL";

constexpr const char* kSkinFragmentShader = R"GLSL(#version 300 es
precision highp float;

uniform sampler2D u_albedo;
uniform vec4 u_baseColor;
uniform float u_alphaCutoff;
uniform vec3 u_lightDir;
uniform vec3 u_lightColor;
uniform vec3 u_ambientColor;

in vec3 v_viewPos;
in vec3 v_viewNrm;
in vec2 v_uv;

out vec4 o_color;

void main() {
    vec4 tex = texture(u_albedo, v_uv) * u_baseColor;
    if (u_alphaCutoff > 0.0 && tex.a < u_alphaCutoff) {
        discard;
    }

    vec3 N = normalize(v_viewNrm);
    if (!gl_FrontFacing) {
        N = -N;
    }
    vec3 V = normalize(-v_viewPos);
    vec3 L = normalize(u_lightDir);

    // Wrapped half-Lambert diffuse for smooth anime/character shading in MH3 lighting
    float NdotL = dot(N, L);
    float wrapDiff = clamp(NdotL * 0.55 + 0.45, 0.0, 1.0);
    float directDiff = max(NdotL, 0.0);
    float diff = mix(wrapDiff, directDiff, 0.40);

    // Subtle Blinn-Phong specular + soft rim light
    vec3 H = normalize(L + V);
    float spec = pow(max(dot(N, H), 0.0), 28.0) * 0.16;
    float rim = pow(1.0 - max(dot(N, V), 0.0), 3.2) * 0.14;

    vec3 lit = tex.rgb * (u_ambientColor + u_lightColor * diff) + u_lightColor * (spec + rim);
    o_color = vec4(lit, 1.0);
}
)GLSL";

GLuint CompileShader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        SKIN_LOG("Shader compile error (%s): %s", type == GL_VERTEX_SHADER ? "VS" : "FS", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

void ResetGpuCacheOnContextLoss() {
    g_gl.program = 0;
    g_gl.boneUbo = 0;
    g_gl.whiteTex = 0;
    g_gl.gpuAssets.clear();
}

bool EnsureGlResources() {
    if (g_gl.program != 0 && glIsProgram(g_gl.program) == GL_TRUE) {
        return true;
    }
    if (g_gl.program != 0) {
        ResetGpuCacheOnContextLoss();
    }

    GLuint vs = CompileShader(GL_VERTEX_SHADER, kSkinVertexShader);
    GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kSkinFragmentShader);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        SKIN_LOG("Program link error: %s", log);
        glDeleteProgram(prog);
        return false;
    }

    g_gl.program = prog;
    g_gl.locProj = glGetUniformLocation(prog, "u_proj");
    g_gl.locBaseColor = glGetUniformLocation(prog, "u_baseColor");
    g_gl.locAlphaCutoff = glGetUniformLocation(prog, "u_alphaCutoff");
    g_gl.locLightDir = glGetUniformLocation(prog, "u_lightDir");
    g_gl.locLightColor = glGetUniformLocation(prog, "u_lightColor");
    g_gl.locAmbientColor = glGetUniformLocation(prog, "u_ambientColor");
    g_gl.locAlbedo = glGetUniformLocation(prog, "u_albedo");

    const GLuint blockIdx = glGetUniformBlockIndex(prog, "SkinBones");
    if (blockIdx != GL_INVALID_INDEX) {
        glUniformBlockBinding(prog, blockIdx, 0);
    }

    glGenBuffers(1, &g_gl.boneUbo);
    glBindBuffer(GL_UNIFORM_BUFFER, g_gl.boneUbo);
    glBufferData(GL_UNIFORM_BUFFER, CustomSkins::kMaxSkinBones * 3 * 4 * sizeof(float), nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    glGenTextures(1, &g_gl.whiteTex);
    glBindTexture(GL_TEXTURE_2D, g_gl.whiteTex);
    const uint8_t white[4] = {255, 255, 255, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

SkinGpuAsset* EnsureGpuAsset(const std::string& path) {
    std::shared_ptr<SkinAsset> cpu;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_loadedSkin && g_loadedSkin->path == path) {
            cpu = g_loadedSkin;
        }
    }
    if (!cpu || !cpu->valid) return nullptr;

    auto it = g_gl.gpuAssets.find(path);
    if (it != g_gl.gpuAssets.end() && it->second.uploaded) {
        if (it->second.fileStamp == cpu->fileStamp) {
            return &it->second;
        }
        // File was modified on disk: cleanly delete old GL objects before re-uploading!
        for (GLuint tid : it->second.textures) {
            if (tid) glDeleteTextures(1, &tid);
        }
        for (const auto& p : it->second.primitives) {
            if (p.vao) glDeleteVertexArrays(1, &p.vao);
            if (p.vbo) glDeleteBuffers(1, &p.vbo);
            if (p.ebo) glDeleteBuffers(1, &p.ebo);
        }
        g_gl.gpuAssets.erase(it);
    }

    SkinGpuAsset gpu;
    gpu.path = path;
    gpu.fileStamp = cpu->fileStamp;

    // Upload RGBA8 textures with mipmaps
    gpu.textures.reserve(cpu->textures.size());
    for (const auto& t : cpu->textures) {
        GLuint tid = 0;
        glGenTextures(1, &tid);
        glBindTexture(GL_TEXTURE_2D, tid);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, GLsizei(t.width), GLsizei(t.height), 0, GL_RGBA, GL_UNSIGNED_BYTE, t.rgba.data());
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        gpu.textures.push_back(tid);
    }
    glBindTexture(GL_TEXTURE_2D, 0);

    // Upload skinned mesh VAOs/VBOs/EBOs
    gpu.primitives.reserve(cpu->primitives.size());
    for (const auto& p : cpu->primitives) {
        SkinPrimitiveGpu gp{};
        gp.textureIndex = p.textureIndex;
        std::memcpy(gp.baseColor, p.baseColor, sizeof(gp.baseColor));
        gp.alphaCutoff = p.alphaCutoff;
        gp.doubleSided = p.doubleSided;
        gp.indexCount = GLsizei(p.indices.size());

        glGenVertexArrays(1, &gp.vao);
        glGenBuffers(1, &gp.vbo);
        glGenBuffers(1, &gp.ebo);

        glBindVertexArray(gp.vao);
        glBindBuffer(GL_ARRAY_BUFFER, gp.vbo);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(p.vertices.size() * sizeof(SkinVertex)), p.vertices.data(), GL_STATIC_DRAW);

        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gp.ebo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(p.indices.size() * sizeof(uint32_t)), p.indices.data(), GL_STATIC_DRAW);

        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(offsetof(SkinVertex, px)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(offsetof(SkinVertex, nx)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(offsetof(SkinVertex, u)));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(offsetof(SkinVertex, j)));
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(SkinVertex), reinterpret_cast<void*>(offsetof(SkinVertex, w)));

        glBindVertexArray(0);
        gpu.primitives.push_back(gp);
    }

    gpu.uploaded = true;
    auto res = g_gl.gpuAssets.insert_or_assign(path, std::move(gpu));
    return &res.first->second;
}

} // namespace

// ============================================================================
// Public API Implementation
// ============================================================================

namespace CustomSkins {

std::string GetSkinsDirectory() {
    const auto dirs = GetCandidateSkinDirs();
    if (dirs.empty()) return "mods/skins";
    std::error_code ec;
    std::filesystem::create_directories(dirs.front(), ec);
    return dirs.front();
}

std::vector<SkinEntry> ListAvailableSkins() {
    std::vector<SkinEntry> out;
    std::unordered_map<std::string, bool> seen;
    const auto dirs = GetCandidateSkinDirs();
    if (!dirs.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dirs.front(), ec);
    }

    for (const auto& dir : dirs) {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            auto ext = ToLowerAscii(entry.path().extension().string());
            if (ext != ".glb") continue;
            const std::string fname = entry.path().filename().string();
            if (seen.count(fname)) continue;
            seen[fname] = true;
            SkinEntry se;
            se.id = fname;
            se.displayName = MakeDisplayName(fname);
            se.path = entry.path().string();
            out.push_back(std::move(se));
        }
    }

    std::sort(out.begin(), out.end(), [](const SkinEntry& a, const SkinEntry& b) {
        return a.displayName < b.displayName;
    });
    return out;
}

std::string GetActiveSkinId() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    return g_activeSkinId;
}

void SetActiveSkinId(const std::string& skinId) {
    std::string resolved;
    std::shared_ptr<SkinAsset> loaded;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (skinId.empty()) {
            g_activeSkinId.clear();
            g_activeSkinPath.clear();
            g_loadedSkin.reset();
            g_hasActiveSkin.store(false, std::memory_order_release);
            return;
        }
        resolved = ResolveSkinPathLocked(skinId);
        const uint64_t diskStamp = resolved.empty() ? 0 : ComputeFileStamp(resolved);
        if (skinId == g_activeSkinId && g_loadedSkin && g_loadedSkin->valid &&
            g_loadedSkin->path == resolved && g_loadedSkin->fileStamp == diskStamp) {
            return;
        }
        g_activeSkinId = skinId;
        g_activeSkinPath = resolved;
    }

    if (resolved.empty()) {
        SKIN_LOG("Skin '%s' not found in mods/skins/", skinId.c_str());
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_loadedSkin.reset();
        g_hasActiveSkin.store(false, std::memory_order_release);
        return;
    }

    loaded = LoadGlbAsset(resolved);
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_activeSkinPath == resolved) {
            g_loadedSkin = loaded;
            g_hasActiveSkin.store(loaded && loaded->valid, std::memory_order_release);
        }
    }
}

bool HasActiveSkin() noexcept {
    return g_hasActiveSkin.load(std::memory_order_acquire);
}

void BeginFrame() {
    std::lock_guard<std::mutex> lock(g_skeletonMutex);
    g_drawnViewsThisFrame.clear();
    if (g_worldToCamera.size() > 512) {
        g_worldToCamera.clear();
    }
}

void NoteViewCamera(uint32_t worldMtxAddr, uint32_t cameraAddr) {
    if (!HasActiveSkin() || !InRam(worldMtxAddr) || !InRam(cameraAddr)) return;
    if (!Memory::Contains(cameraAddr, 48)) return;
    Mat34 cam = ReadGuestMat34(cameraAddr);
    std::lock_guard<std::mutex> lock(g_skeletonMutex);
    g_worldToCamera[worldMtxAddr] = {cam, 0};
}

bool InterceptModelSceneDraw(uint32_t scnMdl, bool isXlu) {
    if (!HasActiveSkin() || !InRam(scnMdl) || !Memory::Contains(scnMdl, 0x124)) {
        return false;
    }

    uint32_t bodyScnMdl = 0;
    bool isLocalHunterMesh = false;

    const uint32_t cb = Memory::Read32(scnMdl + kCalcWorldCallback);
    if (InRam(cb) && Memory::Contains(cb, 16)) {
        const uint32_t vt = Memory::Read32(cb);
        if (vt == kArmorCallbackVt) {
            const uint32_t plw = Memory::Read32(cb + 4);
            if (IsLocalPlayerPlw(plw)) {
                isLocalHunterMesh = true;
                const uint32_t character = Memory::Read32(cb + 8);
                if (InRam(character) && Memory::Contains(character + kCharacterModel, 4)) {
                    bodyScnMdl = Memory::Read32(character + kCharacterModel);
                }
            }
        } else if (vt == kWeaponCallbackVt) {
            // Never hide the weapon! Just note bodyScnMdl if needed.
            return false;
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_skeletonMutex);
        if (isLocalHunterMesh && InRam(bodyScnMdl)) {
            g_localHunterBodyScnMdl = bodyScnMdl;
        } else if (!isLocalHunterMesh && g_localHunterBodyScnMdl != 0 && scnMdl == g_localHunterBodyScnMdl) {
            isLocalHunterMesh = true;
            bodyScnMdl = g_localHunterBodyScnMdl;
        }
    }

    if (!isLocalHunterMesh) {
        return false;
    }

    // Hide vanilla body/armor in both OPA and XLU passes; emit our custom skin once per camera view in OPA!
    if (isXlu || !InRam(bodyScnMdl) || !Memory::Contains(bodyScnMdl, 0xF8) || !NativeFramePacketRecording()) {
        return true;
    }

    std::shared_ptr<SkinAsset> skin;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        skin = g_loadedSkin;
    }
    if (!skin || !skin->valid) return false;

    const uint32_t mdl0 = Memory::Read32(bodyScnMdl + 0xE8);
    const uint32_t worldMtxArray = Memory::Read32(bodyScnMdl + 0xEC);
    const uint32_t partWorldArray = Memory::Read32(scnMdl + 0xEC);
    if (!InRam(mdl0) || !InRam(worldMtxArray)) return true;

    std::lock_guard<std::mutex> lock(g_skeletonMutex);

    // Find active camera matrix recorded during G3dCalcView for either this part or the body model
    Mat34 cam{};
    bool hasCam = false;
    if (auto it = g_worldToCamera.find(partWorldArray); it != g_worldToCamera.end()) {
        cam = it->second.view;
        hasCam = true;
    } else if (auto it2 = g_worldToCamera.find(worldMtxArray); it2 != g_worldToCamera.end()) {
        cam = it2->second.view;
        hasCam = true;
    }
    if (!hasCam) return true;

    const uint64_t viewHash = HashCamera(cam, bodyScnMdl);
    if (std::find(g_drawnViewsThisFrame.begin(), g_drawnViewsThisFrame.end(), viewHash) != g_drawnViewsThisFrame.end()) {
        return true; // Already submitted for this hunter + camera pass this frame
    }
    g_drawnViewsThisFrame.push_back(viewHash);

    // Analyze MH3 skeleton and build retarget plan if model or skin changed
    if (!g_cachedMh3Skel.valid || g_cachedMh3Skel.mdl0Addr != mdl0) {
        g_cachedMh3Skel = AnalyzeMh3Skeleton(mdl0);
        g_cachedPlan.mdl0Addr = 0;
    }
    if (!g_cachedMh3Skel.valid) return false;

    if (g_cachedPlan.mdl0Addr != mdl0 || g_cachedPlan.skinPath != skin->path || g_cachedPlan.fileStamp != skin->fileStamp) {
        g_cachedPlan = BuildRetargetPlan(*skin, g_cachedMh3Skel);
    }

    // Read live MH3 world bone matrices & compute world rotation deltas R_delta[b] = R_live * R_bind^T
    const size_t mh3BoneCount = g_cachedMh3Skel.bones.size();
    std::vector<Mat3> mh3Delta(mh3BoneCount, Mat3Identity());
    std::vector<Vec3> mh3WorldPos(mh3BoneCount);
    for (size_t b = 0; b < mh3BoneCount; ++b) {
        const auto& mb = g_cachedMh3Skel.bones[b];
        const uint32_t addr = worldMtxArray + mb.mtxId * 0x30u;
        if (Memory::Contains(addr, 0x30)) {
            const Mat34 w = ReadGuestMat34(addr);
            mh3WorldPos[b] = {w.m[3], w.m[7], w.m[11]};
            const Mat3 rLive = Mat3Orthonormalize(w);
            mh3Delta[b] = Mat3Mul(rLive, Mat3Transpose(mb.bindRot));
        }
    }

    const int mh3Pelvis = g_cachedMh3Skel.canonicalToMh3[int(CanonicalBone::Hips)];
    if (mh3Pelvis < 0 || size_t(mh3Pelvis) >= mh3BoneCount) return false;

    const Mat3 pelvisDelta = mh3Delta[mh3Pelvis];
    const Vec3 pelvisWorldPos = mh3WorldPos[mh3Pelvis] +
                                Mat3MulVec(pelvisDelta, Vec3{0.0f, g_cachedPlan.pelvisOffsetY, 0.0f});

    // Hierarchical retargeting (root -> leaves)
    const size_t glbCount = std::min<size_t>(skin->bones.size(), kMaxSkinBones);
    std::vector<Mat3> liveRot(glbCount, pelvisDelta);
    std::vector<Vec3> livePos(glbCount, pelvisWorldPos);

    for (int j : skin->topoOrder) {
        if (j < 0 || size_t(j) >= glbCount) continue;
        const int p = skin->bones[j].parent;
        const int mb = g_cachedPlan.glbToMh3[j];

        if (mb >= 0 && size_t(mb) < mh3BoneCount) {
            liveRot[j] = Mat3Mul(mh3Delta[mb], g_cachedPlan.restAlign[j]);
        } else if (p >= 0 && size_t(p) < glbCount) {
            liveRot[j] = liveRot[p];
        } else {
            liveRot[j] = pelvisDelta;
        }

        if (j == g_cachedPlan.glbPelvisIdx) {
            livePos[j] = pelvisWorldPos;
        } else if (p >= 0 && size_t(p) < glbCount) {
            const Vec3 localBindOffset = g_cachedPlan.scaledBind[j] - g_cachedPlan.scaledBind[p];
            livePos[j] = livePos[p] + Mat3MulVec(liveRot[p], localBindOffset);
        } else if (g_cachedPlan.glbPelvisIdx >= 0) {
            // Root bone (above pelvis): place at pelvisWorldPos - pelvisDelta * pelvisBindOffset
            const Vec3 relToPelvis = g_cachedPlan.scaledBind[j] - g_cachedPlan.scaledBind[g_cachedPlan.glbPelvisIdx];
            livePos[j] = pelvisWorldPos + Mat3MulVec(pelvisDelta, relToPelvis);
        }
    }

    // Assemble final view-space skin matrices:
    //   M_world_skin[j] * v_glb = liveRot[j] * (S_yaw * v_glb - scaledBind[j]) + livePos[j]
    //   M_view_skin[j] = cam * M_world_skin[j]
    SkinDrawSubmission sub;
    sub.skinPath = skin->path;
    sub.boneCount = uint32_t(glbCount);

    const float sx = g_cachedPlan.scale * g_cachedPlan.yawFlip;
    const float sy = g_cachedPlan.scale;
    const float sz = g_cachedPlan.scale * g_cachedPlan.yawFlip;

    for (size_t j = 0; j < glbCount; ++j) {
        const Mat3& R = liveRot[j];
        const Vec3 T = livePos[j] - Mat3MulVec(R, g_cachedPlan.scaledBind[j]);
        Mat34 worldSkin{};
        worldSkin.m[0] = R.m[0] * sx; worldSkin.m[1] = R.m[1] * sy; worldSkin.m[2] = R.m[2] * sz; worldSkin.m[3] = T.x;
        worldSkin.m[4] = R.m[3] * sx; worldSkin.m[5] = R.m[4] * sy; worldSkin.m[6] = R.m[5] * sz; worldSkin.m[7] = T.y;
        worldSkin.m[8] = R.m[6] * sx; worldSkin.m[9] = R.m[7] * sy; worldSkin.m[10] = R.m[8] * sz; worldSkin.m[11] = T.z;

        const Mat34 viewSkin = Mat34Mul(cam, worldSkin);
        std::memcpy(&sub.boneMatrices[j * 12], viewSkin.m, sizeof(float) * 12);
    }

    RecordNativeCustomSkin(sub);
    return true;
}

void RenderCustomSkin(const SkinDrawSubmission& sub,
                      const NativeDrawSnapshot& drawSnap,
                      const NativeLightingSnapshot& lightSnap) {
    if (sub.boneCount == 0 || sub.skinPath.empty()) return;
    if (!EnsureGlResources()) return;
    SkinGpuAsset* gpu = EnsureGpuAsset(sub.skinPath);
    if (!gpu || !gpu->uploaded) return;

    const auto saved = aurora::gl::save_offscreen_state();

    // Extract view-space directional light + ambient from MH3's active lighting snapshot
    Vec3 lightDir{0.35f, 0.80f, 0.48f};
    Vec3 lightCol{0.92f, 0.90f, 0.86f};
    Vec3 ambCol{0.42f, 0.44f, 0.48f};

    const auto& slots = lightSnap.lights;
    const float ar = float(slots.ambient.r) / 255.0f;
    const float ag = float(slots.ambient.g) / 255.0f;
    const float ab = float(slots.ambient.b) / 255.0f;
    if (ar + ag + ab > 0.08f) {
        ambCol = {std::clamp(ar * 0.95f + 0.14f, 0.18f, 0.72f),
                  std::clamp(ag * 0.95f + 0.14f, 0.18f, 0.72f),
                  std::clamp(ab * 0.95f + 0.14f, 0.18f, 0.72f)};
    }

    float bestLuma = 0.0f;
    for (int i = 0; i < 8; ++i) {
        if ((slots.valid_mask & (1u << i)) == 0) continue;
        const auto& l = slots.lights[i];
        if ((l.flags & MH3_LIGHT_ENABLED) == 0) continue;
        const float lr = float(l.color.r) / 255.0f;
        const float lg = float(l.color.g) / 255.0f;
        const float lb = float(l.color.b) / 255.0f;
        const float luma = lr * 0.299f + lg * 0.587f + lb * 0.114f;
        if (luma > bestLuma) {
            Vec3 d = Normalize(Vec3{l.position.v[0], l.position.v[1], l.position.v[2]});
            if (Length(d) < 0.5f) {
                d = Normalize(Vec3{-l.direction.v[0], -l.direction.v[1], -l.direction.v[2]});
            }
            if (Length(d) > 0.5f) {
                bestLuma = luma;
                lightDir = d;
                lightCol = {std::clamp(lr, 0.25f, 1.15f),
                            std::clamp(lg, 0.25f, 1.15f),
                            std::clamp(lb, 0.25f, 1.15f)};
            }
        }
    }

    // Upload bone UBO
    const uint32_t boneCount = std::min(sub.boneCount, kMaxSkinBones);
    glBindBuffer(GL_UNIFORM_BUFFER, g_gl.boneUbo);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, GLsizeiptr(boneCount * 12 * sizeof(float)), sub.boneMatrices.data());
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_gl.boneUbo);

    // Convert Wii GX projection (clip.z in [-w, 0], near=-w, far=0) to GL Reversed-Z [-w, +w]
    // matching mh3_draw_state.c:36 and native_shader_source.cpp:423.
    float proj[16];
    std::memcpy(proj, drawSnap.draw.projection, sizeof(proj));
    const bool normalVp = (drawSnap.draw.viewport[4] <= drawSnap.draw.viewport[5]);
    for (int c = 0; c < 4; ++c) {
        const float zc = proj[8 + c];
        const float wc = proj[12 + c];
        const float depthC = normalVp ? -zc : (zc + wc);
        proj[8 + c] = 2.0f * depthC - wc;
    }

    static bool s_loggedFirstRender = false;
    if (!s_loggedFirstRender) {
        s_loggedFirstRender = true;
        // Project pelvis view position to verify NDC
        const float vx = sub.boneMatrices[1 * 12 + 3];
        const float vy = sub.boneMatrices[1 * 12 + 7];
        const float vz = sub.boneMatrices[1 * 12 + 11];
        const float cx = proj[0]*vx + proj[1]*vy + proj[2]*vz + proj[3];
        const float cy = proj[4]*vx + proj[5]*vy + proj[6]*vz + proj[7];
        const float cz = proj[8]*vx + proj[9]*vy + proj[10]*vz + proj[11];
        const float cw = proj[12]*vx + proj[13]*vy + proj[14]*vz + proj[15];
        SKIN_LOG("First RenderCustomSkin: prims=%zu bones=%u normalVp=%d view=(%.1f,%.1f,%.1f) ndc=(%.2f,%.2f,%.3f) w=%.1f",
                 gpu->primitives.size(), boneCount, normalVp ? 1 : 0, vx, vy, vz,
                 cw != 0.f ? cx/cw : 0.f, cw != 0.f ? cy/cw : 0.f, cw != 0.f ? cz/cw : 0.f, cw);
    }

    // Configure GLES 3.00 state for Reversed-Z 3D character rendering
    glUseProgram(g_gl.program);
    glUniformMatrix4fv(g_gl.locProj, 1, GL_FALSE, proj);
    glUniform3f(g_gl.locLightDir, lightDir.x, lightDir.y, lightDir.z);
    glUniform3f(g_gl.locLightColor, lightCol.x, lightCol.y, lightCol.z);
    glUniform3f(g_gl.locAmbientColor, ambCol.x, ambCol.y, ambCol.z);
    glUniform1i(g_gl.locAlbedo, 0);

    glDisable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_GEQUAL); // Reversed-Z depth buffer!
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, 0);

    // Remember: gl_Position.y = -projected.y flips screen-space winding (CCW -> CW)
    glFrontFace(GL_CW);
    glCullFace(GL_BACK);

    for (const auto& p : gpu->primitives) {
        if (p.doubleSided) {
            glDisable(GL_CULL_FACE);
        } else {
            glEnable(GL_CULL_FACE);
        }

        const GLuint tid = (p.textureIndex >= 0 && size_t(p.textureIndex) < gpu->textures.size())
                               ? gpu->textures[p.textureIndex]
                               : g_gl.whiteTex;
        glBindTexture(GL_TEXTURE_2D, tid);
        glUniform4fv(g_gl.locBaseColor, 1, p.baseColor);
        glUniform1f(g_gl.locAlphaCutoff, p.alphaCutoff);

        glBindVertexArray(p.vao);
        glDrawElements(GL_TRIANGLES, p.indexCount, GL_UNSIGNED_INT, nullptr);
    }

    glBindVertexArray(0);
    glFrontFace(GL_CCW);

    aurora::gl::restore_offscreen_state(saved);
    aurora::gl::invalidate_state();
}

} // namespace CustomSkins
