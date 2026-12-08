/*
 * 特性:
 *   - 兼容 v4 / v5 Chrome 窄头 / v5 Edge 宽头 (自动探测)
 *   - 资源槽位按魔数自动识别压缩算法: zstd (Chrome/Edge 160+ 的 15 级) 或 gzip
 *   - 原 JS 一字节不动
 *   - 偏移保持单调非递减, pak 结构合法
 *   - 幂等（检测到 hook 标记直接跳过）
 *   - 默认不备份文件, 需要备份修改 nobak = false
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>
#include <algorithm>
#include <optional>
#include <ranges>
#include <string_view>
#include <zstd.h>

#pragma warning (disable:4838)
#pragma warning (disable:4245)

// miniz.h 是"仅声明"版本（内部 define MINIZ_HEADER_FILE_ONLY 后 include miniz.c），
// 单独 include 它只为拿到 mz_deflate/mz_deflateInit2 等底层符号（-fast 分级压缩用），
// 必须包在 extern "C" 里以匹配 C 编译器产生的链接名。
#include "mini_gzip.h"
extern "C" {
#include "gzip/miniz.h"
}

static inline uint32_t R32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static inline void W32(uint8_t* p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}

struct PakLayout {
    bool     wide;
    uint32_t version;
    uint8_t  encoding;
    uint32_t count;
    uint32_t alias;
    size_t   hdr_len;
    size_t   entry_tbl_off;
    size_t   alias_tbl_off;
};

// Windows MSVC / macOS / BSD 等平台的 libc 没有 memmem, 此处提供一份可移植实现.
// Linux(glibc)、Android(bionic)、MinGW 自带, 直接用系统版本以避免重定义.
#if !defined(__GLIBC__) && !defined(__BIONIC__)
static const void *
memmem(const void *l, size_t l_len, const void *s, size_t s_len)
{
    char *cur, *last;
    const char *cl = (const char *)l;
    const char *cs = (const char *)s;

    /* we need something to compare */
    if (l_len == 0 || s_len == 0)
        return NULL;
 
    /* "s" must be smaller or equal to "l" */
    if (l_len < s_len)
        return NULL;
 
    /* special case where s_len == 1 */
    if (s_len == 1)
        return memchr(l, (int)*cs, l_len);
 
    /* the last position where its possible to find "s" in "l" */
    last = (char *)cl + l_len - s_len;
 
    for (cur = (char *)cl; cur <= last; cur++)
        if (cur[0] == cs[0] && memcmp(cur, cs, s_len) == 0)
            return cur;
 
    return NULL;
}
#endif

static std::vector<std::string> StringSplit(std::string_view str,
                                     const char delim,
                                     std::string_view enclosure = "") {
  std::vector<std::string> result;
  auto parts = std::views::split(str, delim);
  for (const auto& part : parts) {
    std::string_view part_sv(part);
    if (!enclosure.empty()) {
      if (!part_sv.empty() && part_sv.front() == enclosure.front()) {
        part_sv.remove_prefix(1);
      }
      if (!part_sv.empty() && part_sv.back() == enclosure.back()) {
        part_sv.remove_suffix(1);
      }
    }
    result.emplace_back(part_sv);
  }
  return result;
}

// Compression html.
static std::string& ltrim(std::string& s) {
  auto it = std::ranges::find_if_not(
      s, [](unsigned char c) { return std::isspace(c); });
  s.erase(s.begin(), it);
  return s;
}

static std::string& rtrim(std::string& s) {
  auto reversed_view = s | std::views::reverse;
  auto it = std::ranges::find_if_not(
      reversed_view, [](unsigned char c) { return std::isspace(c); });
  s.erase(it.base(), s.end());
  return s;
}

static std::string& trim(std::string& s) {
  return ltrim(rtrim(s));
}

static void compression_html(std::string& html) {
  auto lines = StringSplit(html, '\n');
  html.clear();
  for (auto& line : lines) {
    html += '\n';
    html += trim(line);
  }
}

static bool ReplaceStringInPlace(std::string& subject,
                          std::string_view search,
                          std::string_view replace) {
  bool find = false;
  size_t pos = 0;
  while ((pos = subject.find(search, pos)) != std::string::npos) {
    subject.replace(pos, search.length(), replace);
    pos += replace.length();
    find = true;
  }
  return find;
}

static bool DetectPak(const uint8_t* buf, size_t fsz, PakLayout* L) {
    if (fsz < 12) return false;
    uint32_t ver = R32(buf);
    if (ver != 4 && ver != 5) return false;
    L->version = ver;
    L->encoding = buf[4];

    if (ver == 4) {
        L->wide = false;
        L->hdr_len = 12;
        uint16_t k = *(const uint16_t*)(buf+8);
        L->count = k-1;
        L->alias = 0;
        L->entry_tbl_off = 12;
        size_t tend = 12 + (size_t)(L->count+1)*6;
        L->alias_tbl_off = tend;
        if (tend >= fsz) return false;
        uint32_t fo = R32(buf+12+2);
        if (fo != tend) return false;
        uint32_t pr = fo;
        for (uint32_t i=1;i<=L->count;i++){
            uint32_t o=R32(buf+12+i*6+2);
            if(o<pr) return false;
            pr=o;
        }
        return true;
    }
    for(int w=0;w<2;w++){
        size_t hl=w?16:12;
        if(fsz<hl) continue;
        uint32_t c=w?R32(buf+8):(uint32_t)*(const uint16_t*)(buf+8);
        uint32_t a=w?R32(buf+12):(uint32_t)*(const uint16_t*)(buf+10);
        if(c==0||c>500000) continue;
        if(a>500000) continue;
        size_t isz=w?8:6, asz=w?8:4;
        size_t ete=hl+(size_t)(c+1)*isz;
        size_t tend=ete+(size_t)a*asz;
        if(tend>=fsz) continue;
        uint32_t fo=R32(buf+hl+(w?4u:2u));
        if(fo!=tend) continue;
        bool ok=true; uint32_t pr=fo;
        for(uint32_t i=1;i<=c;i++){
            uint32_t o=R32(buf+hl+(size_t)i*isz+(w?4u:2u));
            if(o<pr){ok=false;break;}
            pr=o;
        }
        if(!ok) continue;
        for(uint32_t i=0;i<a;i++){
            uint32_t idx=w?R32(buf+ete+(size_t)i*asz+4)
                          :(uint32_t)*(const uint16_t*)(buf+ete+(size_t)i*asz+2);
            if(idx>=c){ok=false;break;}
        }
        if(!ok) continue;
        L->wide=!!w; L->hdr_len=hl; L->count=c; L->alias=a;
        L->entry_tbl_off=hl; L->alias_tbl_off=ete;
        return true;
    }
    return false;
}

static uint8_t* EntPtr(uint8_t* buf, const PakLayout& L, uint32_t i,
                       uint32_t* out_id, uint32_t* out_off) {
    size_t isz = L.wide?8:6;
    uint8_t* p = buf + L.entry_tbl_off + (size_t)i*isz;
    if(out_id)  *out_id  = L.wide?R32(p):(uint32_t)*(const uint16_t*)p;
    if(out_off) *out_off = R32(p + (L.wide?4:2));
    return p;
}

// ---- 标准 CRC-32（与 zlib 的 crc32(0, ...) 完全一致）----
// 不直接用迷你库里的 mz_crc32：它的累加器类型是 unsigned long，在 LP64 平台
// (Linux/macOS) 为 64 位，`crc = ~crc` 与 `crc >> 4` 会把高位垃圾移位污染进低
// 32 位，算出的并非标准 CRC-32（在 Windows LLP64 下 unsigned long 是 32 位，
// 反而恰好正确）。gzip 流末尾的 CRC 会被 Chromium/Edge 侧的 zlib 校验，一旦不符
// 资源就解压失败、补丁静默失效，所以这里统一自己算，保证任何平台产出都正确。
static uint32_t Crc32Std(const uint8_t* p, size_t n) {
    static uint32_t t[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = t[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// ---- 解压：mini_gzip 的 mini_gz_start + mini_gz_unpack ----
// 传进来的 s/n 是**整条 gzip 流**（即整个槽位），末尾 4 字节就是该流的 ISIZE=明文长度。
static std::vector<uint8_t> GzDec(const uint8_t* s, size_t n) {
    std::vector<uint8_t> out;
    if (n < 18 || s[0]!=0x1F || s[1]!=0x8B || s[2]!=0x08) return out;
    uint32_t raw_len = R32(s + n - 4);                  // gzip ISIZE == 明文长度
    if (raw_len == 0 || raw_len > (64u<<20)) return out;
    struct mini_gzip gz;
    memset(&gz, 0, sizeof(gz));
    if (mini_gz_start(&gz, s, n) != 0) return out;
    // mini_gzip 的已知缺陷：mini_gz_start 只跳过 XLEN(2B)，没有跳过 FEXTRA 数据本身，
    // 此时 data_ptr 会指向填零区而不是 deflate 流。带 FEXTRA 的输入（本工具 FEXTRA
    // 回写产物）需要在这里手工把 data_ptr 前移 fextra_len 字节予以纠正。
    if ((s[3] & 0x04) != 0) {
        if ((size_t)gz.fextra_len > gz.data_len) return out;
        gz.data_ptr += gz.fextra_len;
        gz.data_len -= gz.fextra_len;
    }
    if (gz.data_len == 0) return out;
    // 注意：mini_gz_unpack 在错误返回前会 free(mem_out)，所以缓冲必须 malloc 分配，
    // 并且一旦返回负数就不能再 free 一次（否则 double free）。
    uint8_t* buf = (uint8_t*)malloc((size_t)raw_len + 64);
    if (!buf) return out;
    int got = mini_gz_unpack(&gz, buf, (size_t)raw_len + 64);
    if (got < 0) return out;                            // 缓冲已被库内 free
    if ((size_t)got != (size_t)raw_len) { free(buf); return out; }  // ISIZE 与实解不符 -> 数据可疑
    out.assign(buf, buf + (size_t)got);
    free(buf);
    return out;
}

// ---- 压缩：默认级别直接复用 mini_gzip 的 gzip_compress() ----
// mini_gzip 的 gzip_compress() 把级别写死为最高压缩级别、不能传参；为了让 -fast
// 仍然有效，非 9 级时改用同一套 miniz 后端手工拼 gzip 头/尾（产出格式与
// gzip_compress() 一致：FLG=0 的完整 gzip 流）。
static std::vector<uint8_t> GzEncMiniz(const uint8_t* s, size_t n, int level) {
    std::vector<uint8_t> v;
    size_t cap = 10 + n + (n >> 3) + 64 + 8;            // 原始 deflate 最坏情况的宽松上界
    v.resize(cap);
    static const uint8_t kGzHdr[10] = {0x1F,0x8B,0x08,0x00,0,0,0,0,0x00,0xFF};
    memcpy(v.data(), kGzHdr, 10);
    mz_stream z; memset(&z, 0, sizeof(z));
    if (mz_deflateInit2(&z, level, MZ_DEFLATED, -MZ_DEFAULT_WINDOW_BITS, 9,
                        MZ_DEFAULT_STRATEGY) != MZ_OK) return {};
    z.next_in   = (const unsigned char*)s;
    z.avail_in  = (unsigned)n;
    z.next_out  = v.data() + 10;
    z.avail_out = (unsigned)(cap - 10);
    int r = mz_deflate(&z, MZ_FINISH);
    size_t dn = (size_t)z.total_out;
    mz_deflateEnd(&z);
    if (r != MZ_STREAM_END) return {};
    v.resize(10 + dn + 8);
    W32(v.data() + 10 + dn,     Crc32Std(s, n));                // CRC32（标准值）
    W32(v.data() + 10 + dn + 4, (uint32_t)(n & 0xFFFFFFFFu));    // ISIZE
    return v;
}

static std::vector<uint8_t> GzEnc(const uint8_t* s, size_t n, size_t* out_n, int lv=9) {
    std::vector<uint8_t> v;
    if (lv == 9) {
        // gzip_compress 返回值是 malloc 出来的，必须用 free 释放
        size_t olen = 0;
        void* p = gzip_compress(const_cast<uint8_t*>(s), n, &olen);
        if (!p) return v;
        v.assign((uint8_t*)p, (uint8_t*)p + olen);
        free(p);
        // gzip_compress() 内部用 mz_crc32 填 CRC，而 mz_crc32 在 LP64 平台会算错
        // （见上方 Crc32Std 的说明）。这里重算并回填末尾 8 字节，保证任何平台产出的
        // pak 都能通过 Chromium/Edge 侧 zlib 的 CRC 校验。
        if (v.size() >= 18) {
            W32(&v[v.size()-8], Crc32Std(s, n));
            W32(&v[v.size()-4], (uint32_t)(n & 0xFFFFFFFFu));
        }
    } else {
        v = GzEncMiniz(s, n, lv);
        if (v.empty()) return v;
    }
    if (out_n) *out_n = v.size();
    return v;
}

// ---- zstd：Chrome/Edge 160+ 的 resources.pak 改用 zstd(15 级) 压缩 ----
// 与 gzip 旧格式一致：槽位本身就是一条完整 zstd 帧，长度 = 槽位长度，
// 不依赖 pak 头里的 encoding 字段，逐条目按帧魔数 28 B5 2F FD 探测。
static inline bool IsZstd(const uint8_t* p, size_t n) {
    return n >= 8 && p[0]==0x28 && p[1]==0xB5 && p[2]==0x2F && p[3]==0xFD;
}

static std::vector<uint8_t> ZstdDec(const uint8_t* s, size_t n) {
    std::vector<uint8_t> out;
    if (!IsZstd(s, n)) return out;
    unsigned long long raw = ZSTD_getFrameContentSize(s, n);
    if (raw == ZSTD_CONTENTSIZE_ERROR) return out;
    if (raw != ZSTD_CONTENTSIZE_UNKNOWN) {
        if (raw == 0 || raw > (64ull<<20)) return out;
        out.resize((size_t)raw);
        size_t got = ZSTD_decompress(out.data(), out.size(), s, n);
        if (ZSTD_isError(got) || got != (size_t)raw) { out.clear(); return out; }
        return out;
    }
    // 帧头未记录 content size 时退化为流式解压
    ZSTD_DStream* ds = ZSTD_createDStream();
    if (!ds) return out;
    ZSTD_initDStream(ds);
    ZSTD_inBuffer in{s, n, 0};
    out.resize(1u<<16);
    size_t opos = 0; bool ok = false;
    for (;;) {
        if (opos == out.size()) {
            if (out.size() >= (64u<<20)) break;
            out.resize(out.size()<<1);
        }
        ZSTD_outBuffer ob{out.data()+opos, out.size()-opos, 0};
        size_t r = ZSTD_decompressStream(ds, &ob, &in);
        if (ZSTD_isError(r)) break;
        opos += ob.pos;
        if (r == 0) { ok = true; break; }                      // 帧正常结束
        if (in.pos == in.size && ob.pos == 0) break;           // 输入耗尽仍未结束 -> 截断
    }
    ZSTD_freeDStream(ds);
    if (!ok) { out.clear(); return out; }
    out.resize(opos);
    return out;
}

// 与 Chrome/Edge 160+ 的 resources.pak 保持同一压缩级别
static constexpr int kZstdLevel = 15;

static std::vector<uint8_t> ZstdEnc(const uint8_t* s, size_t n, int level) {
    std::vector<uint8_t> v;
    size_t cap = ZSTD_compressBound(n);
    if (ZSTD_isError(cap)) return v;
    v.resize(cap);
    size_t got = ZSTD_compress(v.data(), v.size(), s, n, level);
    if (ZSTD_isError(got)) return {};
    v.resize(got);
    return v;
}

// 槽位解压统一入口：优先按 zstd（160+）探测，否则走 gzip 老逻辑
static std::vector<uint8_t> SlotDec(const uint8_t* s, size_t n) {
    if (IsZstd(s, n)) return ZstdDec(s, n);
    return GzDec(s, n);
}

// ---- Edge 专属特征匹配：自动定位 PageDataService 目标资源 ----
// 不硬编码资源 ID。特征选用 Edge fork Chromium 后自己加的内部同步函数名
// innerUpdatePageDataFromRemote，它只出现在 PageDataService 核心模块里，
// Chrome 原版没有这个名字，误命中概率为 0。同时要求资源内包含 getPageData
// 作为双保险，避免未来某个版本碰巧出现相似字符串。
static const char kMarkerInner[] = "innerUpdatePageDataFromRemote";
static const char kMarkerGetPage[] = "/settings-about-page>";

// 返回值：命中的 entry 索引（不是资源 id）；找不到返回 (uint32_t)-1
// out_id / out_off / out_next 用于回填资源 id 和槽位起止 offset
static uint32_t FindEdgeTargetResourceId(const uint8_t* buf,
                                         const PakLayout& L,
                                         uint32_t* out_id,
                                         size_t*   out_off,
                                         size_t*   out_next,
                                         const bool ischorme) {
    for (uint32_t i=0; i<L.count; i++) {
        uint32_t id, off, nid, noff;
        EntPtr(const_cast<uint8_t*>(buf), L, i,   &id,  &off);
        EntPtr(const_cast<uint8_t*>(buf), L, i+1, &nid, &noff);
        size_t sz = (size_t)noff - (size_t)off;
        if (sz < 256) continue;                      // 太小不可能是核心模块（小于 256 字节的是小 chunk）
        const uint8_t* p = buf + off;
        // 槽位就是一条完整压缩流（gzip 或 160+ 的 zstd），整段传入
        if (!(p[0]==0x1F && p[1]==0x8B && p[2]==0x08) && !IsZstd(p, sz)) continue;  // 不是 gzip / zstd
        if (sz < 18) continue;
        std::vector<uint8_t> js = SlotDec(p, sz);
        if (js.empty()) continue;

        const void* m1 = memmem(js.data(), js.size(), ischorme ? kMarkerGetPage: kMarkerInner, ischorme ? strlen(kMarkerGetPage) : strlen(kMarkerInner));
        if (m1) {
            if (out_id)   *out_id   = id;
            if (out_off)  *out_off  = off;
            if (out_next) *out_next = noff;
            return i;
        }
    }
    return (uint32_t)-1;
}

/*
 函数说明：对字符串中所有指定的子串进行替换
 参数：
string resource_str           //源字符串
string sub_str                //被替换子串
string new_str                //替换子串
返回值: string
*/
static std::string
subreplace(std::string resource_str, std::string sub_str, std::string new_str)
{
    std::string dst_str = resource_str;
    std::string::size_type pos = 0;
    while((pos = dst_str.find(sub_str)) != std::string::npos)   //替换所有指定子串
    {
        dst_str.replace(pos, sub_str.length(), new_str);
    }
    return dst_str;
}

static std::vector<uint8_t> dec_stream(const char *key) {
static const unsigned char generate_resource[3692] = {
  '\x1F', '\x8B', '\x08', '\x08', '\x45', '\xC6', '\x16', '\x6B', '\x02', '\x03', '\x37', '\x30', '\x37', '\x38', '\x33', '\x2E',
  '\x6A', '\x73', '\x00', '\xED', '\x1A', '\x6B', '\x73', '\xDC', '\xD4', '\xF5', '\xAF', '\xC8', '\x05', '\xF4', '\xC0', '\xBB',
  '\xDA', '\x47', '\x4C', '\x60', '\xBC', '\x56', '\x3C', '\x7E', '\xD5', '\xF5', '\xE0', '\xD8', '\x99', '\xDD', '\x85', '\x74',
  '\xC6', '\x36', '\x19', '\xAD', '\x74', '\x77', '\x57', '\xB6', '\x56', '\x52', '\xA4', '\xBB', '\x5E', '\x2F', '\x96', '\x66',
  '\x92', '\x94', '\x36', '\x30', '\x43', '\x09', '\x33', '\x4D', '\x81', '\xA4', '\xCC', '\x10', '\x5A', '\xA0', '\x19', '\x86',
  '\x06', '\xA6', '\x85', '\x02', '\x81', '\x90', '\x1F', '\xD3', '\x64', '\x6D', '\x7F', '\xE2', '\x2F', '\xF4', '\xDC', '\x87',
  '\x1E', '\xBB', '\x6B', '\x9B', '\x4C', '\xE1', '\x63', '\x87', '\x60', '\x49', '\xE7', '\x9E', '\x7B', '\xCF', '\xB9', '\xE7',
  '\x7D', '\xCF', '\xDD', '\x8A', '\xDC', '\xEC', '\x3A', '\x06', '\xB6', '\x5C', '\x47', '\x56', '\xF6', '\x77', '\x75', '\x5F',
  '\x68', '\x6B', '\x4D', '\xB5', '\x85', '\xF0', '\x05', '\xBD', '\x85', '\x16', '\x75', '\xAC', '\xE7', '\xDA', '\x01', '\x03',
  '\xD4', '\x90', '\xEE', '\x1B', '\xED', '\x2A', '\x0A', '\xBA', '\x76', '\x3A', '\xE8', '\x36', '\x02', '\xE4', '\xEF', '\x22',
  '\x53', '\x73', '\x50', '\x4F', '\xB8', '\x88', '\xF4', '\x9D', '\x1A', '\xC2', '\xB2', '\x92', '\x33', '\xDA', '\xBA', '\xD3',
  '\x02', '\x68', '\x31', '\xE7', '\x21', '\xC7', '\xB4', '\x9C', '\x16', '\xBC', '\xD9', '\x7A', '\x80', '\xE7', '\x2C', '\x53',
  '\xCB', '\x97', '\x72', '\xCD', '\xAE', '\x6D', '\x2F', '\xBA', '\x0E', '\x02', '\xE8', '\xE2', '\xFC', '\xB2', '\x56', '\xAC',
  '\xC4', '\x2C', '\x08', '\x1D', '\xDD', '\xDF', '\x91', '\x91', '\xB2', '\x6F', '\x35', '\xE5', '\x09', '\x44', '\xA8', '\xCE',
  '\x61', '\xEC', '\x5B', '\x8D', '\x2E', '\x46', '\xB2', '\x64', '\x02', '\xC1', '\x3C', '\x32', '\x5B', '\xC8', '\xF3', '\x24',
  '\x45', '\xD9', '\x47', '\x6A', '\x80', '\xFB', '\x36', '\xFC', '\x05', '\x5E', '\x7D', '\xD7', '\x43', '\x3E', '\xEE', '\x03',
  '\x8E', '\x15', '\x78', '\xB6', '\xDE', '\x97', '\x72', '\x92', '\x03', '\xEB', '\xC3', '\xC3', '\xEA', '\x78', '\xAE', '\x8F',
  '\x75', '\x07', '\x4B', '\x4A', '\x85', '\xE2', '\x9E', '\xB0', '\x60', '\x4E', '\x2A', '\x01', '\x06', '\xE7', '\x7B', '\x72',
  '\x32', '\x8A', '\x12', '\x96', '\x4C', '\x84', '\xBC', '\x05', '\xD7', '\xB6', '\x91', '\x81', '\x65', '\xDF', '\x75', '\x71',
  '\x4E', '\x37', '\x0C', '\x65', '\x9F', '\xBC', '\xA9', '\x97', '\xBB', '\xC8', '\xEF', '\xD7', '\x10', '\x19', '\x72', '\xFD',
  '\x39', '\xDB', '\x96', '\xA5', '\x67', '\x25', '\x45', '\x6D', '\xBA', '\xFE', '\x92', '\x6E', '\xB4', '\x53', '\xB9', '\xC2',
  '\x7E', '\x60', '\x8E', '\xEA', '\x75', '\x83', '\x36', '\xBC', '\x57', '\x60', '\x6F', '\xC0', '\x49', '\x5B', '\x37', '\xDD',
  '\x5E', '\x15', '\x56', '\x51', '\xB2', '\x04', '\xB2', '\x03', '\x94', '\x50', '\xA4', '\x54', '\x7C', '\x84', '\xBB', '\xBE',
  '\x23', '\xC0', '\x57', '\x44', '\xF4', '\xB3', '\x54', '\xAD', '\x5E', '\xAA', '\x2E', '\x69', '\x05', '\x79', '\xF0', '\xB7',
  '\x2B', '\x83', '\x0F', '\x3E', '\x1E', '\xFC', '\xE5', '\xCB', '\xC1', '\x3B', '\x5F', '\x0C', '\xDE', '\xFD', '\xF7', '\xE3',
  '\xEB', '\xF7', '\x8F', '\x6E', '\xDE', '\x0A', '\x07', '\x9F', '\xFE', '\x35', '\x85', '\xDE', '\xBA', '\x76', '\x70', '\xEB',
  '\xFB', '\x83', '\x9B', '\x1F', '\x1C', '\xBD', '\xF9', '\xF9', '\xE1', '\xA7', '\x1F', '\x85', '\x73', '\x8E', '\x80', '\x7C',
  '\xDF', '\xF5', '\x05', '\xD7', '\x30', '\xBA', '\xBE', '\x8F', '\x4C', '\xA1', '\xD7', '\xB6', '\x6C', '\x24', '\x18', '\x6D',
  '\x64', '\xEC', '\x80', '\x96', '\x94', '\x82', '\x95', '\xAB', '\xAE', '\x5F', '\xBC', '\x54', '\x9F', '\x5B', '\xD6', '\x0A',
  '\xAF', '\xC8', '\xB5', '\xFA', '\xDC', '\xDA', '\xE2', '\x5C', '\x75', '\x31', '\x0F', '\xB0', '\xFC', '\xC2', '\xFA', '\x5A',
  '\x7D', '\x6E', '\x65', '\x6D', '\xA9', '\x1A', '\x2E', '\x54', '\x09', '\x80', '\x3C', '\x56', '\x57', '\xD6', '\x5E', '\xA4',
  '\xEF', '\xB5', '\xA5', '\x7A', '\x7D', '\x65', '\x6D', '\xB9', '\x36', '\xFC', '\x31', '\xFF', '\x52', '\xBD', '\xBE', '\xBE',
  '\x16', '\x23', '\xD7', '\xD7', '\x97', '\x97', '\x57', '\x97', '\x94', '\xA7', '\x0B', '\x94', '\xC4', '\xC2', '\x6A', '\x0D',
  '\xB6', '\xF0', '\x4A', '\xB8', '\x19', '\x28', '\xB2', '\xE1', '\xE7', '\x7D', '\xB7', '\x17', '\x82', '\x72', '\x30', '\x30',
  '\x11', '\xB0', '\x0F', '\xD0', '\x99', '\xA9', '\xDB', '\xA0', '\x44', '\xFA', '\x09', '\xFF', '\xE7', '\x0D', '\xD7', '\xC1',
  '\xBA', '\xE5', '\x20', '\x3F', '\x84', '\x09', '\xB6', '\xE5', '\xEC', '\x90', '\x11', '\x45', '\xDE', '\x0C', '\xC2', '\xA7',
  '\x95', '\x42', '\x0E', '\x36', '\x56', '\x33', '\x74', '\x67', '\x0E', '\x67', '\xCD', '\xC9', '\x46', '\x7A', '\xB3', '\x8E',
  '\xF6', '\xB0', '\xBC', '\x07', '\x1A', '\xA3', '\x62', '\x94', '\xF7', '\x54', '\x0C', '\x80', '\x05', '\x58', '\x0B', '\x39',
  '\x38', '\x0C', '\x25', '\x49', '\x99', '\x04', '\x58', '\x2A', '\xF5', '\xD9', '\xEC', '\x47', '\x16', '\x77', '\x1A', '\x50',
  '\x53', '\xAB', '\xE8', '\x7A', '\xEB', '\xCD', '\xC4', '\x50', '\x15', '\xAE', '\x22', '\x07', '\xEC', '\x9A', '\xA9', '\xD7',
  '\xD3', '\x7D', '\x98', '\xB2', '\x64', '\xA3', '\x0E', '\x3C', '\xE2', '\xE1', '\x11', '\x70', '\x85', '\x68', '\xD3', '\xD7',
  '\xA8', '\x99', '\x13', '\x62', '\x6B', '\xAE', '\x89', '\x66', '\x87', '\xBE', '\x64', '\x65', '\x9A', '\x2E', '\xC9', '\xE7',
  '\xFB', '\xA2', '\xE8', '\xAB', '\x6D', '\x37', '\xC0', '\xB3', '\xEC', '\x41', '\x07', '\x53', '\x96', '\xDA', '\x96', '\x89',
  '\x96', '\x7C', '\x7F', '\xD9', '\x76', '\x1B', '\xBA', '\x2D', '\x23', '\x3B', '\xC8', '\x79', '\x6E', '\x0F', '\x81', '\x96',
  '\x99', '\x5F', '\x3B', '\x6E', '\x4F', '\x03', '\x9F', '\x45', '\x2A', '\xBC', '\xC8', '\xD4', '\x0A', '\xE1', '\x25', '\x9F',
  '\x88', '\x6D', '\xA6', '\x5C', '\x2C', '\xC6', '\x8C', '\x16', '\x2B', '\xA9', '\x34', '\x01', '\xA9', '\x02', '\x16', '\x2D',
  '\x93', '\x25', '\x2C', '\x90', '\xAD', '\x35', '\x03', '\x2B', '\xAB', '\x36', '\x72', '\x5A', '\xB8', '\x5D', '\xB1', '\x26',
  '\x27', '\xD9', '\xE2', '\x7B', '\x1A', '\x40', '\x37', '\xAC', '\x2D', '\xB2', '\xEC', '\x04', '\x88', '\x58', '\x6F', '\xAD',
  '\xE9', '\x1D', '\x14', '\x86', '\x7B', '\xA7', '\xFA', '\x30', '\xD1', '\xA8', '\xE5', '\x74', '\x11', '\x99', '\xB5', '\xA7',
  '\x1A', '\x60', '\x8B', '\x26', '\xC8', '\x47', '\x14', '\xD3', '\x77', '\x4E', '\x28', '\xC5', '\x24', '\xC4', '\xB0', '\x96',
  '\xD1', '\xAB', '\xEA', '\x23', '\xF0', '\x78', '\x03', '\xC9', '\x85', '\xCD', '\x60', '\xB2', '\xD0', '\xCA', '\x49', '\x02',
  '\xB8', '\x20', '\xD0', '\xEB', '\xB0', '\x3D', '\x4E', '\x80', '\x8E', '\x31', '\x5F', '\xE5', '\xDC', '\x99', '\x62', '\x31',
  '\x0C', '\x27', '\x98', '\x03', '\x81', '\x6A', '\x03', '\x2C', '\x63', '\x65', '\x78', '\x69', '\xB0', '\x28', '\x8D', '\x48',
  '\x35', '\x07', '\xFE', '\xA1', '\xED', '\x25', '\x1B', '\xDF', '\x81', '\x8D', '\xEF', '\xCC', '\x3C', '\x2F', '\x8A', '\x00',
  '\xAE', '\xEC', '\xC4', '\x9B', '\xC6', '\x2D', '\x4D', '\x06', '\x40', '\xBA', '\x5B', '\x89', '\x90', '\x76', '\x5F', '\xF2',
  '\x20', '\x18', '\x2D', '\xE8', '\x01', '\x22', '\x81', '\xD0', '\xD6', '\x08', '\x86', '\x01', '\xC1', '\x2F', '\x88', '\x71',
  '\x08', '\x5B', '\xDC', '\xCB', '\x38', '\x13', '\x2D', '\x25', '\x0C', '\xB9', '\x53', '\x30', '\x88', '\x61', '\x2B', '\x24',
  '\xC4', '\xF4', '\xC8', '\xE4', '\x4A', '\xC3', '\x87', '\xB8', '\x1A', '\x11', '\x86', '\xA8', '\xD1', '\xC1', '\x8B', '\x12',
  '\xC1', '\x12', '\x30', '\x0C', '\xF6', '\xE0', '\xF6', '\x9E', '\x4C', '\xC2', '\x84', '\x5F', '\xDD', '\x31', '\xDA', '\xAE',
  '\x5F', '\x89', '\xE7', '\x4E', '\x14', '\xE4', '\x83', '\x37', '\x5E', '\x1F', '\xBC', '\xFF', '\x59', '\xF8', '\x32', '\xF2',
  '\x03', '\xB0', '\x20', '\x65', '\x33', '\x78', '\x76', '\x63', '\xFA', '\xC7', '\xEF', '\x6F', '\x6F', '\xCD', '\xC2', '\xDB',
  '\xA6', '\x39', '\xB9', '\xA9', '\xC2', '\x9F', '\x02', '\x63', '\x89', '\x50', '\x1A', '\xF5', '\x1C', '\x65', '\x9F', '\xC6',
  '\x6B', '\xE2', '\x86', '\x15', '\xB6', '\xB8', '\x06', '\xEF', '\x11', '\x98', '\x02', '\x62', '\x02', '\x8A', '\x85', '\x59',
  '\xCE', '\xC8', '\x72', '\x1B', '\x64', '\xB9', '\x3D', '\x73', '\xB6', '\xB2', '\x4D', '\xC4', '\x08', '\x23', '\x6C', '\x53',
  '\x65', '\xA6', '\x2D', '\x78', '\xD2', '\xED', '\x92', '\x0F', '\x1E', '\x1E', '\xB0', '\x85', '\x6D', '\x94', '\xEF', '\xF9',
  '\xBA', '\xC7', '\x5D', '\x9D', '\x8B', '\xA8', '\x3C', '\x2C', '\x55', '\x60', '\x06', '\xC8', '\x19', '\x65', '\x2E', '\xAE',
  '\x88', '\x72', '\x86', '\x7B', '\x60', '\x82', '\x09', '\x6F', '\xF4', '\x8B', '\x88', '\x6E', '\x82', '\x3B', '\x06', '\xC8',
  '\xA0', '\xAD', '\x07', '\x17', '\xD8', '\x07', '\xF1', '\x18', '\x45', '\x69', '\x74', '\xC1', '\xF0', '\x38', '\x64', '\x0E',
  '\xCB', '\x6C', '\x66', '\x12', '\x83', '\x4B', '\x51', '\xEC', '\x21', '\xA9', '\xDB', '\xF1', '\x14', '\x48', '\x7C', '\x56',
  '\xF6', '\x59', '\x40', '\xF0', '\xC3', '\x30', '\x4E', '\x8C', '\x2A', '\x10', '\x00', '\x30', '\xF7', '\xAC', '\x4A', '\x02',
  '\xD6', '\x4D', '\x13', '\xC0', '\x15', '\x92', '\x36', '\xCF', '\x77', '\xB1', '\x4E', '\x56', '\x5A', '\x67', '\x63', '\xBE',
  '\xEC', '\x3A', '\x14', '\x84', '\x14', '\x95', '\xA3', '\xCB', '\x7E', '\x6E', '\x9F', '\x7A', '\xC4', '\xAA', '\x05', '\x5E',
  '\x8F', '\xFD', '\x2E', '\xCA', '\x05', '\xDD', '\x06', '\xF6', '\x11', '\x62', '\x1F', '\x90', '\xB6', '\x7C', '\xDD', '\xC0',
  '\xC8', '\x27', '\x39', '\x99', '\x82', '\xA2', '\x4C', '\xA8', '\xCA', '\x6E', '\x89', '\x45', '\x15', '\xAA', '\x1C', '\x4F',
  '\x33', '\x5D', '\xA3', '\x4B', '\x02', '\x91', '\x6A', '\x80', '\xC8', '\x30', '\xE2', '\x61', '\x89', '\x24', '\xD1', '\x5D',
  '\xC8', '\x85', '\xDE', '\x48', '\xB6', '\xA4', '\xD2', '\x86', '\x3C', '\xC9', '\x6C', '\x2B', '\xCF', '\x45', '\xC8', '\x10',
  '\x69', '\x22', '\x6E', '\xF9', '\x96', '\x09', '\x79', '\xAC', '\xDB', '\x71', '\x34', '\xA9', '\x24', '\x14', '\x84', '\x7C',
  '\x49', '\x4A', '\xC6', '\x7A', '\x96', '\x89', '\xDB', '\x00', '\x2E', '\x16', '\x9F', '\x49', '\x81', '\xA0', '\xA2', '\x96',
  '\xE5', '\xD4', '\x5D', '\x4F', '\x93', '\x5E', '\xF0', '\xF6', '\x52', '\x78', '\x13', '\x4C', '\xAC', '\x66', '\xBD', '\x8A',
  '\x00', '\xBF', '\x9C', '\x85', '\x1B', '\xAE', '\x0D', '\x5A', '\x94', '\x9E', '\x3A', '\x8B', '\xC8', '\x7F', '\x04', '\xAE',
  '\x7B', '\xA4', '\xBE', '\x58', '\x20', '\xA2', '\x91', '\x47', '\x76', '\x43', '\xC2', '\x03', '\xDD', '\xAD', '\xC4', '\xB7',
  '\x2E', '\x34', '\xFA', '\x10', '\x1A', '\x14', '\xE6', '\x09', '\x27', '\xEE', '\x5D', '\x87', '\x0D', '\xE9', '\x23', '\x3B',
  '\x6F', '\xFB', '\xA8', '\x09', '\x1B', '\x6F', '\x63', '\xEC', '\x05', '\xD3', '\x85', '\x42', '\xCB', '\xC2', '\xED', '\x6E',
  '\x03', '\xB8', '\xE9', '\x14', '\x20', '\x4F', '\x38', '\xBA', '\x15', '\x14', '\x6C', '\xAB', '\x41', '\xCB', '\x8C', '\x86',
  '\x8D', '\xD8', '\xFC', '\x21', '\x7E', '\x8B', '\xC5', '\xE7', '\x5F', '\x30', '\xA7', '\xA4', '\x04', '\x4E', '\xDC', '\x68',
  '\x11', '\x19', '\xAE', '\x4F', '\xD5', '\xAE', '\xB1', '\x52', '\x05', '\x46', '\x33', '\xEE', '\xA5', '\x01', '\xD7', '\x6C',
  '\x3D', '\xA1', '\x13', '\x10', '\x89', '\x4F', '\x4E', '\x8E', '\xEE', '\x57', '\x57', '\x9E', '\x54', '\x00', '\x42', '\x49',
  '\x9D', '\x52', '\x8B', '\x82', '\x0C', '\x02', '\xE0', '\x0C', '\x2B', '\x44', '\x10', '\xDC', '\x94', '\xBD', '\xE3', '\x2D',
  '\x45', '\x36', '\x7A', '\xE0', '\x9E', '\xBD', '\x21', '\x0A', '\xE3', '\x96', '\x94', '\x2D', '\x99', '\x8E', '\x5D', '\x26',
  '\xF5', '\x21', '\x6E', '\x74', '\xE3', '\x6B', '\x10', '\x5F', '\x67', '\x38', '\xA2', '\xC8', '\x9E', '\x3C', '\x4F', '\x92',
  '\x61', '\x85', '\x43', '\x2C', '\x07', '\x3C', '\x01', '\xCF', '\x99', '\xDB', '\x10', '\xEA', '\x93', '\x0C', '\x2A', '\x4B',
  '\x0D', '\x04', '\x61', '\x05', '\x35', '\x10', '\xD8', '\x91', '\x94', '\xF3', '\xA0', '\xC4', '\x83', '\xD0', '\x23', '\x24',
  '\xEB', '\xC5', '\x93', '\xB3', '\x7B', '\xF0', '\x8E', '\x65', '\x79', '\x24', '\x0C', '\xEC', '\x9F', '\x9A', '\xF1', '\xD2',
  '\xD8', '\x34', '\xEC', '\x0B', '\x43', '\xF1', '\x89', '\xE5', '\xC3', '\xD1', '\x18', '\x15', '\xC7', '\x91', '\xCA', '\x78',
  '\x1C', '\x79', '\xB5', '\xFD', '\xA2', '\xE5', '\x98', '\xDC', '\x39', '\x75', '\x6D', '\x63', '\x2B', '\x47', '\x88', '\x63',
  '\xBF', '\x4F', '\x42', '\x8A', '\xA3', '\xEF', '\x5A', '\x2D', '\x1D', '\xAA', '\x4C', '\xD5', '\x06', '\xDE', '\xBB', '\x50',
  '\x7E', '\x07', '\xA2', '\x78', '\x0C', '\x30', '\xCE', '\x97', '\x84', '\x7F', '\xC6', '\xFB', '\xC9', '\x48', '\x74', '\x2F',
  '\x3A', '\x2B', '\x4B', '\x8F', '\xC1', '\x02', '\xEE', '\x95', '\xC8', '\xD0', '\xB1', '\x41', '\x8A', '\xD6', '\xFD', '\xE8',
  '\x44', '\x46', '\x4E', '\x5E', '\xE2', '\xD4', '\xE9', '\x5D', '\xD0', '\xE7', '\xEA', '\x89', '\x4B', '\x0C', '\x8D', '\x8E',
  '\x2F', '\x93', '\x98', '\x7A', '\xFC', '\xC2', '\x0D', '\x42', '\x14', '\x4F', '\x1A', '\xA1', '\x4C', '\xC5', '\x74', '\x4E',
  '\x47', '\xCA', '\x90', '\x63', '\xD5', '\x86', '\xAE', '\x6E', '\xBB', '\x96', '\x23', '\x43', '\x08', '\x20', '\xE9', '\x7D',
  '\x95', '\x28', '\x9B', '\xA5', '\x77', '\x62', '\xB9', '\x58', '\x0D', '\x6C', '\x0B', '\xCA', '\x8F', '\x62', '\xAE', '\xAC',
  '\x68', '\x9A', '\x26', '\x21', '\x47', '\x4A', '\xCB', '\xA8', '\x91', '\xF1', '\x09', '\x18', '\x7F', '\xB5', '\x9D', '\x19',
  '\x27', '\xEB', '\x07', '\x5A', '\x8A', '\xF2', '\x1C', '\x5D', '\x32', '\xD0', '\x28', '\x5E', '\xDE', '\x70', '\xA4', '\x30',
  '\x8C', '\x3F', '\x82', '\x96', '\x34', '\x66', '\x3D', '\xE5', '\x31', '\x9F', '\x63', '\x31', '\xA3', '\x6E', '\x79', '\x23',
  '\x5E', '\xF7', '\x33', '\x43', '\x3D', '\x5B', '\x36', '\x8F', '\x2D', '\x2F', '\x13', '\xEF', '\xF9', '\x59', '\x4B', '\x93',
  '\x1A', '\xB6', '\x6B', '\xEC', '\x3C', '\x51', '\xAC', '\x67', '\x11', '\x5D', '\x28', '\xA6', '\x70', '\x0F', '\x12', '\x21',
  '\x39', '\x1F', '\xB2', '\x81', '\xD2', '\xD9', '\x6C', '\xBC', '\x6F', '\xB8', '\xBE', '\x89', '\xFC', '\xAA', '\x6E', '\x5A',
  '\xDD', '\x40', '\x93', '\xA6', '\x4E', '\x48', '\x11', '\x67', '\xB2', '\x70', '\x38', '\x16', '\xA0', '\xDF', '\x20', '\xAB',
  '\xD5', '\x86', '\x08', '\x5A', '\x52', '\x9F', '\x3B', '\x2D', '\x77', '\xC4', '\x34', '\xF6', '\x60', '\x1D', '\xCA', '\x01',
  '\x23', '\x97', '\x07', '\x88', '\x54', '\x61', '\x45', '\x5F', '\xEC', '\x92', '\x80', '\x9D', '\x8D', '\xCD', '\x3B', '\xA0',
  '\x92', '\xE2', '\xAC', '\x54', '\x6F', '\x5B', '\x81', '\x00', '\xFF', '\x70', '\x1B', '\x09', '\xB1', '\x88', '\x84', '\x5D',
  '\x56', '\x4A', '\x09', '\x6E', '\x53', '\x58', '\x02', '\xE9', '\xE5', '\x84', '\xBE', '\xDB', '\x15', '\x1C', '\x04', '\xE9',
  '\x07', '\xBB', '\x02', '\x58', '\xB5', '\xA0', '\x03', '\xBE', '\xE5', '\x9B', '\x79', '\x08', '\x71', '\xB8', '\x0F', '\x40',
  '\xD7', '\x26', '\x23', '\x20', '\x7F', '\xC1', '\xC2', '\x82', '\xCE', '\x56', '\x33', '\x51', '\x53', '\x87', '\x53', '\xB6',
  '\xD0', '\x80', '\x6A', '\x0A', '\x1C', '\x41', '\x15', '\x6A', '\xDD', '\x16', '\x78', '\x24', '\x9E', '\x16', '\xA4', '\x69',
  '\x99', '\x50', '\x2F', '\xCF', '\x4A', '\x47', '\x57', '\x6E', '\x0D', '\xDE', '\xFB', '\x9C', '\x12', '\x11', '\x1E', '\xFD',
  '\xF0', '\x70', '\x70', '\xF3', '\x7D', '\x56', '\xCC', '\xFD', '\xF8', '\xFD', '\x9B', '\x8F', '\x1E', '\xDC', '\x39', '\x7A',
  '\xFF', '\xCA', '\xE1', '\x27', '\x57', '\x1F', '\x3D', '\x78', '\x78', '\x70', '\xF3', '\xEE', '\xC1', '\x67', '\x9F', '\x3D',
  '\xFA', '\xE6', '\x8D', '\xC1', '\x3B', '\xDF', '\x3E', '\xFE', '\xFA', '\xE3', '\xC7', '\xBF', '\xFF', '\xFA', '\xF1', '\x17',
  '\xD7', '\x1F', '\xDF', '\xFB', '\xDD', '\xE1', '\xDD', '\x7F', '\x3C', '\xBE', '\x77', '\xFB', '\xE0', '\xDA', '\xFD', '\xA3',
  '\x3B', '\x6F', '\xC3', '\xFB', '\xC1', '\x95', '\x1B', '\x87', '\x9F', '\x3C', '\x78', '\x7C', '\xEB', '\xEE', '\x7F', '\xAE',
  '\x5C', '\x13', '\x06', '\x6F', '\xDD', '\x3D', '\x7C', '\xE7', '\x13', '\xA8', '\x03', '\x81', '\x9C', '\x74', '\xF8', '\x70',
  '\x98', '\xCE', '\xDB', '\xF7', '\x9F', '\x98', '\xCE', '\x1F', '\x08', '\x9D', '\x7B', '\x3F', '\x1C', '\x3C', '\xB8', '\xF7',
  '\xE8', '\x9B', '\xFB', '\x47', '\xDF', '\xBD', '\x77', '\x78', '\xEF', '\xA3', '\xC1', '\x57', '\x37', '\x0E', '\xFF', '\xFE',
  '\x7A', '\x86', '\xCE', '\x1F', '\xDF', '\xA6', '\x74', '\x7E', '\xD9', '\xB4', '\x5C', '\xB3', '\x56', '\xCF', '\xAC', '\x2D',
  '\x9C', '\x29', '\xC4', '\xFE', '\x50', '\x85', '\xFC', '\x10', '\x60', '\x9F', '\x44', '\x96', '\x5F', '\x3A', '\x3D', '\x67',
  '\x97', '\x1E', '\x4F', '\xD0', '\xA7', '\x27', '\x2F', '\xBD', '\x09', '\x25', '\x1B', '\xA0', '\xD3', '\xCC', '\x75', '\x4C',
  '\x52', '\x22', '\x85', '\x3D', '\xBC', '\xED', '\xA2', '\x95', '\x38', '\x2D', '\x74', '\xB5', '\x1E', '\x18', '\x24', '\x54',
  '\xE2', '\xE0', '\x71', '\x94', '\x3B', '\x95', '\x08', '\x81', '\x16', '\xCB', '\x1B', '\xB3', '\xE2', '\x53', '\x5B', '\x01',
  '\xED', '\xD1', '\x68', '\x05', '\x8B', '\xE5', '\xA0', '\x2E', '\x9C', '\x2B', '\xD8', '\x00', '\xED', '\x54', '\x64', '\xE0',
  '\x71', '\x28', '\x29', '\x4F', '\xD1', '\xC9', '\x9B', '\x85', '\x36', '\xB2', '\xBD', '\xCD', '\x46', '\xB8', '\x59', '\xD0',
  '\x1B', '\x6E', '\x17', '\xC3', '\x9B', '\x07', '\x91', '\x77', '\xC5', '\xD4', '\xE8', '\x67', '\xFC', '\x41', '\x90', '\x8E',
  '\x59', '\xA3', '\xC4', '\xD7', '\xE0', '\x66', '\x3B', '\xCF', '\xAC', '\x36', '\x5D', '\x63', '\x18', '\x3E', '\xBE', '\x40',
  '\x69', '\x8A', '\x69', '\xBF', '\x5C', '\x4A', '\xF5', '\x3F', '\xD4', '\x5A', '\x91', '\xA5', '\xA4', '\x37', '\x40', '\xF9',
  '\xC9', '\x93', '\x85', '\x25', '\x25', '\xA7', '\x97', '\xA6', '\x7E', '\x7A', '\x06', '\xA7', '\x9E', '\xE7', '\xCE', '\xC4',
  '\xE7', '\xA6', '\x3D', '\x82', '\x5D', '\x2B', '\x18', '\x3B', '\xC8', '\x17', '\xB3', '\x67', '\xF3', '\x79', '\xB7', '\x4B',
  '\x7B', '\x58', '\x0B', '\xB6', '\x05', '\x74', '\xAA', '\xA4', '\x4D', '\x43', '\xC3', '\xB4', '\xCF', '\x22', '\xDD', '\x8C',
  '\x06', '\x87', '\x4A', '\x38', '\x90', '\xD3', '\xA8', '\x03', '\x1F', '\x43', '\xD1', '\x1F', '\xA9', '\x6E', '\xB3', '\x49',
  '\x3A', '\x54', '\xB4', '\xA0', '\x81', '\xF8', '\x4F', '\xCE', '\x43', '\x69', '\x1C', '\x27', '\x54', '\x8C', '\x40', '\x03',
  '\x22', '\x0B', '\x6E', '\xC7', '\x03', '\xAB', '\x36', '\x6B', '\xC4', '\x04', '\x49', '\x97', '\x88', '\xE3', '\x18', '\x81',
  '\xEA', '\xB9', '\x81', '\x45', '\x2D', '\x11', '\x12', '\x41', '\xD3', '\xDA', '\x83', '\x9A', '\x3B', '\x0C', '\x01', '\xCC',
  '\xC3', '\x2F', '\xC9', '\x29', '\xD4', '\x42', '\x67', '\x4B', '\xD3', '\x45', '\x72', '\xB8', '\x21', '\xFB', '\x01', '\x51',
  '\x8E', '\xA8', '\x87', '\x42', '\x4B', '\x53', '\x59', '\x99', '\x93', '\x32', '\x09', '\xF0', '\x86', '\xD0', '\x08', '\x4A',
  '\x8A', '\x31', '\x5E', '\xA4', '\xF8', '\x5D', '\xA7', '\xD6', '\x43', '\xC8', '\xA3', '\xED', '\x05', '\xDD', '\x32', '\xA1',
  '\x44', '\x8C', '\x5B', '\x7D', '\x74', '\x33', '\x4D', '\x22', '\xAB', '\x6C', '\x07', '\x06', '\xC3', '\x21', '\x1D', '\x25',
  '\xCD', '\x17', '\x34', '\x76', '\x84', '\x3C', '\xE5', '\xF8', '\x4E', '\x36', '\x03', '\x24', '\x48', '\xB8', '\x2B', '\x85',
  '\x21', '\x7F', '\x9B', '\x62', '\x8E', '\x00', '\x61', '\xB6', '\x0A', '\xEA', '\x24', '\x55', '\x12', '\x2F', '\xBE', '\xB4',
  '\x91', '\x12', '\x8E', '\xF6', '\x1B', '\x17', '\xD8', '\x01', '\xF4', '\x09', '\x1A', '\x18', '\x28', '\xD3', '\xC0', '\x40',
  '\xF1', '\x89', '\x9E', '\xC8', '\xF6', '\xF8', '\x26', '\x98', '\x34', '\xD4', '\xBB', '\x38', '\xBD', '\x55', '\x29', '\x8A',
  '\x32', '\x93', '\xC2', '\x70', '\xF1', '\x00', '\x51', '\xC1', '\x44', '\x7B', '\x70', '\xF6', '\x95', '\xC0', '\xA1', '\x1D',
  '\xDB', '\xD5', '\x4D', '\xA1', '\xEB', '\xC1', '\x44', '\x14', '\x08', '\x2E', '\x6C', '\x4F', '\x22', '\xD5', '\x04', '\x58',
  '\x16', '\x9F', '\x9A', '\x20', '\x1F', '\x5D', '\xB9', '\x7D', '\xF8', '\xF0', '\xFA', '\xE0', '\xCD', '\x37', '\x06', '\x5F',
  '\x5D', '\x3D', '\xBA', '\x7E', '\xE3', '\xF0', '\xDE', '\x87', '\x87', '\x5F', '\x7E', '\x7B', '\x70', '\xFB', '\xB5', '\x93',
  '\xF1', '\x6F', '\x1C', '\x5D', '\x7D', '\xEB', '\xF0', '\xEE', '\xEB', '\x80', '\xFC', '\x08', '\x62', '\xF0', '\x3F', '\xBF',
  '\x63', '\x98', '\x8A', '\xC2', '\x7B', '\xAD', '\xEC', '\xA8', '\x3D', '\xDE', '\x09', '\x88', '\xCF', '\xFF', '\xE9', '\x9F',
  '\xD8', '\x73', '\xC7', '\xB5', '\xA8', '\x70', '\x7D', '\xC4', '\x3D', '\xCE', '\x28', '\x16', '\xF8', '\x2E', '\xB1', '\x8B',
  '\x99', '\x78', '\x94', '\x0B', '\x7D', '\x37', '\x16', '\xBA', '\xA1', '\xF1', '\x91', '\x8D', '\xDD', '\x2D', '\x6A', '\x3E',
  '\x10', '\x28', '\x2D', '\x13', '\x69', '\xD9', '\x8E', '\xA8', '\x91', '\xDB', '\xD8', '\x62', '\xD9', '\x81', '\xB4', '\xFC',
  '\xA8', '\xC6', '\x8D', '\x11', '\xAD', '\xB2', '\xEE', '\x0C', '\x9B', '\x1B', '\xD3', '\xD8', '\x49', '\x3B', '\x53', '\x6C',
  '\x60', '\x63', '\x87', '\x91', '\xC0', '\x8E', '\x96', '\xF4', '\xA7', '\xC8', '\xD6', '\x17', '\xE7', '\x97', '\x45', '\x11',
  '\x3B', '\x60', '\xC8', '\xAE', '\x13', '\xB8', '\xA4', '\x84', '\x70', '\x5B', '\xF2', '\xAF', '\x00', '\x41', '\xD0', '\x84',
  '\x8D', '\x67', '\x82', '\xAD', '\x5F', '\xE5', '\x60', '\x90', '\x35', '\xA8', '\x32', '\x3D', '\xDB', '\x61', '\x6C', '\x83',
  '\x89', '\x22', '\x99', '\x71', '\x52', '\x0B', '\x51', '\x89', '\x88', '\x4D', '\x63', '\xEA', '\xC9', '\x49', '\x97', '\xB4',
  '\xBE', '\x74', '\xFE', '\xC2', '\xEA', '\x5C', '\x7D', '\x89', '\x76', '\x53', '\x25', '\x1A', '\x88', '\xB2', '\xF3', '\x45',
  '\x31', '\xDB', '\xAF', '\x3A', '\x71', '\x65', '\xDE', '\x8A', '\xD9', '\x53', '\x2A', '\x54', '\x4C', '\x4C', '\x11', '\xF0',
  '\xC5', '\x1C', '\xB2', '\x14', '\x45', '\xF1', '\xC9', '\x88', '\x51', '\x5F', '\x5C', '\x79', '\x59', '\xE2', '\x3A', '\x20',
  '\xF2', '\x18', '\xEB', '\x4F', '\x15', '\x58', '\xD7', '\xC5', '\x82', '\x9D', '\xD1', '\xD6', '\x4B', '\xDC', '\x74', '\x71',
  '\xB8', '\xD9', '\xEC', '\xA5', '\x47', '\x2D', '\xD0', '\x06', '\x0B', '\x6B', '\xA2', '\x58', '\xE0', '\x82', '\x18', '\x9D',
  '\x02', '\x28', '\x7B', '\x51', '\x62', '\x13', '\x3B', '\x65', '\xA2', '\xAF', '\xF2', '\xA8', '\xC2', '\xCA', '\xB1', '\xC6',
  '\xFA', '\x89', '\xC6', '\xCA', '\xD4', '\x1D', '\xFB', '\x59', '\x77', '\xA4', '\x8C', '\x0F', '\xF9', '\xDE', '\xE9', '\x6D',
  '\xA2', '\xFE', '\xE8', '\x09', '\x2C', '\x99', '\x1B', '\xB3', '\x63', '\x93', '\xA0', '\x60', '\x5B', '\x33', '\x4C', '\x6E',
  '\x9C', '\x1B', '\x9B', '\x06', '\x06', '\x4A', '\x9C', '\xB7', '\x9D', '\x03', '\x99', '\x22', '\x6C', '\xD8', '\x70', '\x2C',
  '\xE2', '\xC2', '\xEE', '\x2B', '\x71', '\xB3', '\x29', '\xA2', '\x72', '\x10', '\xC5', '\x4C', '\x63', '\x09', '\x8E', '\xCE',
  '\x23', '\x19', '\x49', '\x1D', '\xED', '\x9C', '\x28', '\xFB', '\xA3', '\x07', '\xEE', '\x4A', '\x1C', '\xCC', '\x4A', '\x15',
  '\x1E', '\xBE', '\x8C', '\x1E', '\x5D', '\x7C', '\x82', '\x7D', '\x66', '\x29', '\x0C', '\x3B', '\xD5', '\xC8', '\x5A', '\xB1',
  '\x5F', '\x15', '\xB7', '\x32', '\x6B', '\x46', '\x27', '\x77', '\x88', '\xD3', '\x58', '\x5B', '\x9A', '\x1A', '\x8D', '\xB5',
  '\x86', '\xEE', '\xE8', '\x7E', '\x7F', '\xC9', '\x1E', '\x76', '\xBA', '\xCB', '\x20', '\xB5', '\xCB', '\xD9', '\x50', '\x7A',
  '\x39', '\xF1', '\x6A', '\x16', '\x4B', '\x2F', '\x73', '\x7F', '\xD3', '\x48', '\x44', '\x32', '\xE2', '\x38', '\x33', '\x78',
  '\xF7', '\xCE', '\xE0', '\x5F', '\x7F', '\x86', '\xDA', '\x30', '\x3C', '\x78', '\xED', '\x43', '\xFA', '\x76', '\x5D', '\x51',
  '\xF7', '\xE1', '\x70', '\x54', '\x8C', '\x16', '\x28', '\x1D', '\xFE', '\x21', '\x43', '\xE1', '\x38', '\x5E', '\x35', '\x86',
  '\x10', '\xFD', '\x8E', '\xAE', '\xFE', '\x89', '\x14', '\xAC', '\xD7', '\xEE', '\x2B', '\x61', '\x3A', '\x63', '\x0A', '\x66',
  '\x00', '\x9F', '\x12', '\x0E', '\xE1', '\xAF', '\x03', '\x0E', '\x2A', '\x34', '\x90', '\xD0', '\xD1', '\xC1', '\xBC', '\xD8',
  '\x72', '\x23', '\x15', '\xF5', '\xF0', '\xCC', '\xC1', '\x37', '\x77', '\x60', '\x51', '\xF2', '\x51', '\x2A', '\x46', '\x23',
  '\x14', '\xE3', '\x98', '\x87', '\x15', '\xA2', '\xD3', '\x9F', '\xB8', '\x92', '\xA2', '\x89', '\xC4', '\xD6', '\x8C', '\xD4',
  '\xB8', '\x0C', '\xDB', '\xEA', '\x34', '\x40', '\x52', '\xF4', '\x39', '\x73', '\x96', '\x3D', '\xB9', '\x69', '\x4D', '\x20',
  '\x7B', '\xF8', '\x42', '\x20', '\x0C', '\x47', '\x21', '\xA0', '\x85', '\xA4', '\xBE', '\x69', '\xB8', '\x66', '\x9F', '\x37',
  '\x47', '\xD9', '\x99', '\x6E', '\x14', '\x99', '\x55', '\x13', '\xA4', '\xF4', '\x5C', '\xB2', '\x83', '\xA1', '\x18', '\xEA',
  '\x25', '\x31', '\x14', '\x92', '\xE4', '\x3C', '\x44', '\x80', '\x18', '\x4B', '\x0D', '\xDC', '\x0E', '\x4A', '\x2F', '\xAA',
  '\x92', '\x5B', '\x12', '\x21', '\x09', '\x91', '\x43', '\xA1', '\x2A', '\xBD', '\xD0', '\x91', '\x48', '\x6B', '\x3F', '\x83',
  '\xB2', '\x50', '\xE5', '\x83', '\xA3', '\x03', '\xC7', '\x43', '\xE7', '\x8E', '\x99', '\x1F', '\x5F', '\x26', '\x49', '\x11',
  '\x63', '\xB5', '\xA7', '\x79', '\xC7', '\x57', '\x5F', '\xB3', '\xE7', '\x75', '\xDC', '\x56', '\x9B', '\xB6', '\x0B', '\x32',
  '\xF6', '\x4E', '\x2A', '\xD0', '\x58', '\x6D', '\xA6', '\x4C', '\xB3', '\xB2', '\xC4', '\x0A', '\xEA', '\xAE', '\x7B', '\x91',
  '\xA4', '\x96', '\xDE', '\xB9', '\xA2', '\x28', '\xF6', '\xCE', '\x65', '\x96', '\xE0', '\x15', '\xB5', '\xE5', '\x38', '\xC8',
  '\xBF', '\x48', '\x26', '\x3D', '\x5B', '\x54', '\xCF', '\x26', '\xD2', '\x5A', '\x87', '\xF3', '\x98', '\x5F', '\x43', '\x54',
  '\x3E', '\xC1', '\xFF', '\x2A', '\x37', '\x76', '\xF5', '\x35', '\xBA', '\xE7', '\x64', '\x78', '\x61', '\xFD', '\xFC', '\xFC',
  '\xFA', '\xFC', '\xFA', '\x6F', '\xC7', '\x10', '\x8E', '\x2F', '\x3D', '\x4E', '\x5A', '\xA6', '\x3A', '\xB7', '\xB8', '\xB2',
  '\x9E', '\x5F', '\xAE', '\xAE', '\xBF', '\x74', '\x81', '\xC8', '\x10', '\x2C', '\x8C', '\x69', '\x1B', '\x0C', '\x37', '\xD9',
  '\x3F', '\xEB', '\x78', '\x0F', '\x6D', '\x4A', '\xD9', '\x07', '\x93', '\xF5', '\x78', '\x24', '\x23', '\xAF', '\x51', '\xE2',
  '\xF0', '\xC8', '\x66', '\x91', '\x8D', '\x7F', '\xF3', '\xB0', '\x97', '\x7C', '\xB2', '\x8E', '\x3D', '\xFF', '\x52', '\x1D',
  '\xC8', '\x46', '\xDC', '\x12', '\x6B', '\x56', '\x03', '\x82', '\x65', '\x2B', '\x0C', '\x4F', '\x1B', '\x65', '\x81', '\x99',
  '\x74', '\xB4', '\x9F', '\x14', '\x2F', '\x0D', '\xC5', '\xC7', '\x77', '\x26', '\x94', '\xB1', '\x26', '\x48', '\xC2', '\x6A',
  '\x14', '\x37', '\xEE', '\x79', '\xB9', '\x9A', '\x69', '\xDF', '\xF3', '\x66', '\xBB', '\xDC', '\xE9', '\xE2', '\x80', '\xFA',
  '\x25', '\xBF', '\xB2', '\x8E', '\x5B', '\xF6', '\xF1', '\x0D', '\x36', '\xAB', '\xD6', '\xA1', '\x00', '\xD6', '\x32', '\x17',
  '\xE6', '\xC9', '\xF5', '\x36', '\x91', '\x05', '\x59', '\x41', '\x14', '\xE3', '\xCB', '\x6D', '\x16', '\x0E', '\xA0', '\xF6',
  '\x27', '\x25', '\x4B', '\x80', '\x90', '\x33', '\x7C', '\x47', '\x3E', '\x52', '\x93', '\x92', '\xB9', '\x63', '\x45', '\x29',
  '\xD6', '\x08', '\x98', '\xB4', '\x11', '\xB1', '\xEE', '\x83', '\xA1', '\xC7', '\x17', '\x5A', '\x13', '\x38', '\x36', '\x80',
  '\xE1', '\x0B', '\x1E', '\x47', '\xC3', '\xAA', '\xE3', '\x9A', '\xA8', '\xDE', '\xF7', '\x88', '\x69', '\x94', '\x66', '\xF1',
  '\x34', '\x1E', '\x89', '\x11', '\x64', '\x05', '\x27', '\x0C', '\x09', '\x3F', '\xF4', '\x6A', '\xC2', '\xC9', '\x64', '\x44',
  '\x0A', '\x24', '\x17', '\x13', '\x50', '\xF0', '\x00', '\xDF', '\xBC', '\x27', '\xA7', '\x54', '\xB2', '\xA1', '\xC4', '\x81',
  '\xAD', '\x60', '\x9A', '\x2E', '\x08', '\x46', '\x9C', '\x7B', '\x92', '\x63', '\x01', '\x00', '\xE3', '\x8B', '\x7E', '\xA5',
  '\x42', '\x98', '\xD7', '\x32', '\x17', '\x98', '\x11', '\xED', '\xA7', '\x91', '\xE4', '\x32', '\x74', '\xB2', '\xAD', '\xC4',
  '\xBF', '\x0C', '\x80', '\x11', '\x76', '\x10', '\xB4', '\xED', '\xA1', '\xF0', '\x15', '\x87', '\x40', '\x1A', '\xC5', '\x12',
  '\x52', '\x80', '\x45', '\x4F', '\x20', '\x19', '\x32', '\xC9', '\xEF', '\x0A', '\x4A', '\x11', '\xD9', '\x28', '\xF7', '\x6C',
  '\x1F', '\x41', '\x22', '\x06', '\x0A', '\x8E', '\xD5', '\xA1', '\x67', '\xE6', '\x5F', '\xFB', '\x44', '\x70', '\xA7', '\x0D',
  '\xCA', '\x40', '\x84', '\x17', '\x38', '\xB0', '\xA1', '\xBA', '\xD5', '\x41', '\x70', '\xE8', '\x24', '\xC0', '\xDC', '\x99',
  '\x72', '\xE6', '\x62', '\x25', '\x20', '\x7C', '\xAC', '\x3B', '\x46', '\x7C', '\xA3', '\xF2', '\x33', '\x77', '\xC6', '\x2A',
  '\xE2', '\xF1', '\xFD', '\xA5', '\xBB', '\x4A', '\x0E', '\x85', '\xD1', '\xD0', '\x4F', '\x34', '\xB2', '\x06', '\xC9', '\x31',
  '\xDA', '\xA4', '\x13', '\x61', '\xF7', '\xE5', '\x66', '\x0E', '\x0C', '\x87', '\x92', '\x08', '\xE0', '\xF8', '\xD1', '\x46',
  '\x4E', '\x1A', '\xB4', '\xDC', '\xB8', '\x37', '\xE8', '\x8A', '\xA2', '\xAB', '\x92', '\x53', '\x31', '\x35', '\x0E', '\x2F',
  '\x0C', '\x21', '\xAA', '\x5A', '\xE6', '\x04', '\x29', '\x05', '\x44', '\x91', '\xBF', '\x96', '\x4B', '\xE9', '\x6B', '\x7A',
  '\x88', '\x74', '\x2B', '\x5C', '\x8A', '\x97', '\x2E', '\x31', '\x87', '\xBC', '\x04', '\xCE', '\x89', '\x81', '\x71', '\xA8',
  '\x36', '\xC8', '\x2D', '\x54', '\x7A', '\x0C', '\xB4', '\x9C', '\x6D', '\x60', '\x2E', '\x7B', '\x55', '\x16', '\x6F', '\x9D',
  '\xED', '\xBB', '\x69', '\xF9', '\x01', '\xD6', '\x32', '\x02', '\x8D', '\xB7', '\x4A', '\x07', '\xCE', '\x15', '\xE9', '\xE1',
  '\x96', '\xB9', '\x44', '\x31', '\x67', '\xED', '\x6A', '\xA0', '\x96', '\x15', '\x28', '\x35', '\xFD', '\x5D', '\xA8', '\x63',
  '\x32', '\xBB', '\xC7', '\x93', '\x93', '\x64', '\x13', '\x94', '\x1A', '\x1C', '\x85', '\xCE', '\x3D', '\x57', '\x84', '\x4A',
  '\xDD', '\x46', '\xBA', '\x9F', '\x20', '\x5B', '\xBB', '\x10', '\x0B', '\x20', '\xCF', '\x17', '\x13', '\x0A', '\x6E', '\x94',
  '\xCB', '\xFE', '\x52', '\x83', '\x43', '\x2F', '\xF8', '\x6E', '\xC7', '\x0A', '\x10', '\xD8', '\xC7', '\x36', '\xFD', '\x5D',
  '\x86', '\x12', '\x29', '\xD4', '\xA6', '\x30', '\xB8', '\x96', '\xDB', '\x14', '\xDA', '\xB4', '\x2D', '\x1B', '\xCF', '\x83',
  '\x52', '\xFA', '\xC4', '\x9F', '\xC8', '\x1C', '\xA7', '\x9C', '\xE0', '\xFF', '\xDA', '\xF9', '\xE5', '\xB5', '\x13', '\x45',
  '\x0A', '\x30', '\xF6', '\x5F', '\x71', '\x46', '\xBD', '\xA2', '\xCF', '\x24', '\x00', '\x00'
};
  std::string s;
  std::vector<uint8_t> v;
  std::vector<uint8_t> raw = GzDec(generate_resource, 3692);
  s.assign(raw.begin(), raw.end());
  std::string dst = subreplace(s, "%s", key);
  v.assign(dst.begin(), dst.end());
  return v;
}

static void Usage(void){
    fprintf(stderr,
        "Edge/Chrome resources.pak Disk patch tool\n"
        "lv          Compression Level\n"
        "nobak       Don't make a backup\n");
}

int doBinareFile(const char* path) {
    int lv = 9;
    bool nobak = true;
    bool ischrome = false;
    char *psec = NULL;
    const char *key = " as ";
    char impsym[2] = {0};

    if(!path || *path == 0){Usage();return 1;}

    FILE* fp=fopen(path,"rb");
    if(!fp){perror("[=] Failed to open pak");return 2;}
    fseek(fp,0,SEEK_END); long fsz=ftell(fp); fseek(fp,0,SEEK_SET);
    if(fsz<=0||fsz>512L*1024*1024){fprintf(stderr,"[!] PAK size abnormal %ld\n",fsz);fclose(fp);return 2;}
    std::vector<uint8_t> buf((size_t)fsz);
    if(fread(buf.data(),1,(size_t)fsz,fp)!=(size_t)fsz){perror("[=] Failed to read pak");fclose(fp);return 2;}
    fclose(fp);

    PakLayout L;
    if(!DetectPak(buf.data(),buf.size(),&L)){fprintf(stderr,"[!] Cannot recognize PAK header\n");return 3;}
    printf("[+] PAK: ver=%u enc=%u %s (res=%u alias=%u)\n",
           L.version,L.encoding,L.wide?"Edge Wide Head":"Chrome Narrow Head",L.count,L.alias);
    if(L.encoding!=1){fprintf(stderr,"[!] Not PAK encoded\n");return 3;}

    if (!L.wide) ischrome = true;
    // 不硬编码资源 ID，用 Edge 专属特征自动定位 PageDataService
    uint32_t ti=(uint32_t)-1, tid=0; size_t toff=0, tnext=0;
    ti = FindEdgeTargetResourceId(buf.data(), L, &tid, &toff, &tnext, ischrome);
    if(ti==(uint32_t)-1){
        fprintf(stderr,
                "Browser PageDataService resource not found\n"
                "(Feature：'%s'')\n"
                "Possible reason: The current browser version varies a lot, or the file has been modified by other tools\n",
                ischrome ? kMarkerInner : kMarkerGetPage);
        return 4;
    }
    size_t old_slot = (size_t)(tnext-toff);
    printf("[+] Automatically locate target resources id=%u, idx=%u, off=0x%zX, slot=%zu\n",
           tid, ti, toff, old_slot);

    uint8_t* slot = buf.data()+toff;
    const bool zstd = IsZstd(slot, old_slot);        // 160+ 用 zstd，旧版仍是 gzip
    if(old_slot<18 || (!zstd && (slot[0]!=0x1F||slot[1]!=0x8B||slot[2]!=0x08))){fprintf(stderr,"[!] Illegal compressed slot\n");return 4;}
    if(zstd) printf("[+] Target resource uses zstd compression\n");

    std::vector<uint8_t> js = SlotDec(slot, old_slot);
    if(js.empty()){fprintf(stderr,"[!] Failed to decompress the target resource\n");return 5;}
    printf("[+] Original JS plaintext %zu bytes\n",js.size());

    if(memmem(js.data(), js.size(), "Portable msedge++", 17)){
        printf("[=] Hook already exists[resources id=%u], skipping to keep it idempotent\n", tid);return 0;
    }

    size_t size = js.size();
    if (ischrome) {
        uint8_t* begin = reinterpret_cast<uint8_t*>(js.data());
        std::string html(reinterpret_cast<char*>(begin), size);
        compression_html(html);
        ReplaceStringInPlace(html, R"(?hidden="${!this.showUpdateStatus_}")",
                             R"(hidden="true")");
        ReplaceStringInPlace(html, R"(?hidden="${!this.shouldShowIcons_()}")",
                         R"(hidden="true")");
        const char product_title[] =
            R"({aboutBrowserVersion}</div><div class="secondary">Powered by <a target="_blank" href="https://github.com/adonais/libportable">Portable msedge++</a> )" "1.3.0" " (by adonais)"
            R"(</div>)";
        ReplaceStringInPlace(html, R"({aboutBrowserVersion}</div>)", product_title);
        if (html.length() > size) {
          printf("[=] The source file is too big after the hook\n");
          return 6;
        }
        printf("[+] Start modifying Chrome resource files\n");
        memcpy(begin, html.c_str(), html.length());
        size = html.length();
    } else if (size > 13) {
        if ((psec = (char *)memmem(js.data(), 13, key, 4)) == NULL) {
            printf("[!] No JS import [resources id=%u]\n", tid);return 5;
        } else {
            psec += strlen(key);
            snprintf(impsym, 2, "%s", psec);
            printf("[+] JS import symbol[%s]\n", impsym);
        }
        std::vector<uint8_t> v2 = dec_stream(impsym);
        if(v2.empty()){fprintf(stderr,"[!] Failed to unzip stream resource\n");return 5;}
        js.insert(js.end(), std::make_move_iterator(v2.begin()), std::make_move_iterator(v2.end()));
        size = js.size();
        printf("[+] Append hook %zu bytes -> new plaintext %zu\n", v2.size(), js.size());
    }

    size_t csz=0;
    // 原槽位是 zstd 就用 zstd(15 级) 重新打包，否则沿用 gzip
    std::vector<uint8_t> cnew = zstd ? ZstdEnc(js.data(), size, kZstdLevel)
                                     : GzEnc(js.data(), size, &csz, lv);
    if(cnew.empty()){fprintf(stderr,"[=] Compression failed\n");return 5;}
    csz = cnew.size();
    printf("[+] %s to %zu bytes (original slot %zu, needs expansion %zd)\n",
           zstd?"Compressed(zstd)":"Compressed(gzip)",csz,old_slot,(intptr_t)csz-(intptr_t)old_slot);

    if(!zstd && csz + 2 <= old_slot && (old_slot - csz - 2) <= 0xFFFF){
        // 能原地塞下：把新 gzip 流用 FEXTRA 填零撑满原槽位（不改文件长度、不动偏移表）
        // 槽位本身就是一条完整 gzip 流，长度 = old_slot，不存在额外的"长度尾"
        size_t gz_area = old_slot;
        printf("[+] Sufficient byte budget, FEXTRA in-place writeback (slot %zu, new csz %zu)\n", gz_area, csz);
        std::vector<uint8_t> ns(gz_area,0);
        memcpy(ns.data(),cnew.data(),10);          // 原样拷固定头
        ns[3]=0x04;                                // FLG: 只置 FEXTRA 位
        size_t xlen = gz_area - csz - 2;           // -2 是 XLEN 字段自身开销
        ns[10]=(uint8_t)(xlen&0xFF);
        ns[11]=(uint8_t)(xlen>>8);
        memcpy(ns.data()+12+xlen,cnew.data()+10,cnew.size()-10);  // deflate + CRC32 + ISIZE
        std::vector<uint8_t> v = GzDec(ns.data(),ns.size());
        if(v.size()!=size||memcmp(v.data(),js.data(),size)!=0){
            fprintf(stderr,"[=] Self-check failed\n");return 8;
        }
        if(!nobak){
            std::string bk=std::string(path)+".bak";
            FILE* bf=fopen(bk.c_str(),"wb");
            if(!bf){perror("[=] Backup failed");return 7;}
            fwrite(buf.data(),1,buf.size(),bf);fclose(bf);
            printf("[+] Backup: %s\n",bk.c_str());
        }
        memcpy(slot,ns.data(),gz_area);            // 恰好写满原槽位，长度不变
    } else {
        // 需要扩容：新数据写回原槽位起点，后面数据整体后移，同步更新偏移表
        // 槽位就是一条完整 gzip 流，所以新槽位长 = csz，没有额外的"长度尾"
        size_t new_slot = csz;
        ptrdiff_t delta = (ptrdiff_t)new_slot - (ptrdiff_t)old_slot;
        printf("[+] Need to expand by %td bytes, the rest of the resources will shift back\n",delta);
        if(!nobak){
            std::string bk=std::string(path)+".bak";
            FILE* bf=fopen(bk.c_str(),"wb");
            if(!bf){perror("[=] Backup failed");return 7;}
            fwrite(buf.data(),1,buf.size(),bf);fclose(bf);
            printf("[+] Backup: %s\n",bk.c_str());
        }
        size_t old_end = buf.size();
        size_t new_end = old_end + (size_t)delta;
        buf.resize(new_end, 0);
        // 把 (toff+old_slot) 到 old_end 的数据向后移 delta
        memmove(buf.data() + toff + new_slot,
                buf.data() + toff + old_slot,
                old_end - (toff + old_slot));
        // 写入新压缩 gzip 数据（末尾 CRC32/ISIZE 已在其内部）
        memcpy(buf.data() + toff, cnew.data(), csz);
        // 更新条目表：所有 offset > toff 的（包含目标资源之后的资源 和 哨兵）加 delta
        // 注意：目标资源自己的 offset 没变（toff 不动），它后面第一个条目的 offset 应该是 toff+csz
        size_t isz = L.wide?8:6;
        for(uint32_t i=0;i<=L.count;i++){
            uint8_t* p = buf.data() + L.entry_tbl_off + (size_t)i*isz;
            uint32_t* offp = (uint32_t*)(p + (L.wide?4:2));
            if(i == ti){
                // 自己：offset 保持 toff（不变）
                continue;
            }
            if(*offp > toff){
                *offp = (uint32_t)(*offp + delta);
            }
        }
        // 哨兵（i==L.count）必须等于 new_end
        uint32_t sentry_off = 0;
        EntPtr(buf.data(),L,L.count,nullptr,&sentry_off);
        if(sentry_off != new_end){
            // 显式修正哨兵
            uint8_t* sp = EntPtr(buf.data(),L,L.count,nullptr,nullptr);
            W32(sp+(L.wide?4:2),(uint32_t)new_end);
        }
    }

    // 全局自校验：重新 DetectPak 一次，确认结构合法
    PakLayout L2;
    if(!DetectPak(buf.data(),buf.size(),&L2)){
        fprintf(stderr,"[!] Modified PAK structure verification failed, not writing to disk\n");return 8;
    }
    // 再一次自动定位目标资源 id 并解压自校验
    bool vfy_ok = false;
    for(uint32_t i=0;i<L2.count;i++){
        uint32_t id,off,nid,noff;
        EntPtr(buf.data(),L2,i,&id,&off);
        EntPtr(buf.data(),L2,i+1,&nid,&noff);
        if(id==tid){
            size_t slot_sz = (size_t)noff - (size_t)off;
            if(slot_sz < 18){fprintf(stderr,"[!] The target resource slot is too small\n");return 8;}
            std::vector<uint8_t> v=SlotDec(buf.data()+off, slot_sz);
            if(v.size()!=size||memcmp(v.data(),js.data(),size)!=0){
                fprintf(stderr,"[!] Checksum decompression mismatch\n");return 8;
            }
            vfy_ok = true;
            break;
        }
    }
    if(!vfy_ok){fprintf(stderr,"[!] Self-check couldn't find the target resource\n");return 8;}
    printf("[+] Self-check passed, PAK structure is valid\n");

    FILE* out=fopen(path,"wb");
    if(!out){perror("[=] Write disk failed (Edge/Chrome running?)");return 7;}
    if(fwrite(buf.data(),1,buf.size(),out)!=buf.size()){perror("[=] Failed to write pak");fclose(out);return 7;}
    fclose(out);
    printf("[+] Patch completed: %s (%zu bytes)\n",path,buf.size());
    return 0;
}
