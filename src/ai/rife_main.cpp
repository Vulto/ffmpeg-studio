// `ffmpeg-studio --rife …`: RIFE frame interpolation built into the binary (ncnn; Vulkan loaded at run time,
// CPU with -g -1). Same options and stderr output as rife-ncnn-vulkan (MIT), so presets.c drives it like
// the old external program, in its own process (this binary again).
#include <dirent.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "gpu.h"
#include "rife.h"

extern "C" {
#include "raylib.h"
const char* models_cache_dir(void);
}

static bool is_dir(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
static bool is_file(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }

/* the folders that may hold RIFE model folders (rife, rife-v2.3, rife-v4.6 …), in search order */
static std::vector<std::string> model_roots(void)
{
    std::vector<std::string> c;
    if (const char* e = getenv("FFS_MODELS")) if (*e) c.push_back(e);
    const char* home = getenv("HOME");
    const char* xd = getenv("XDG_DATA_HOME");
    if (xd && *xd) c.push_back(std::string(xd) + "/ffmpeg-studio/models");
    if (home) c.push_back(std::string(home) + "/.local/share/ffmpeg-studio/models");
    c.push_back(models_cache_dir());   /* downloaded on first use (src/models.c) */
    char exe[4096]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) { exe[n] = 0; std::string d(exe); d = d.substr(0, d.rfind('/')); c.push_back(d); c.push_back(d + "/models"); }
    c.push_back("/usr/share/rife-ncnn-vulkan");
    c.push_back("/usr/local/share/rife-ncnn-vulkan");
    c.push_back("/opt/rife-ncnn-vulkan");
    return c;
}

static std::string resolve_model(const std::string& m)
{
    if (m.find('/') != std::string::npos) return is_file(m + "/flownet.param") ? m : "";
    for (auto& r : model_roots()) if (is_file(r + "/" + m + "/flownet.param")) return r + "/" + m;
    return "";
}

extern "C" bool ffs_rife_model_dir(const char* name, char* out, size_t cap)
{
    std::string d = resolve_model(name);
    if (d.empty()) return false;
    snprintf(out, cap, "%s", d.c_str());
    return true;
}

/* for the health check: the first root holding rife* model folders, and their names */
extern "C" int ffs_rife_models(char* dir, size_t cap, char (*names)[48], int max)
{
    for (auto& r : model_roots()) {
        int n = 0;
        DIR* d = opendir(r.c_str());
        for (struct dirent* e; d && (e = readdir(d)) && n < max;)
            if (!strncmp(e->d_name, "rife", 4) && strlen(e->d_name) < 48 && is_file(r + "/" + e->d_name + "/flownet.param"))
                snprintf(names[n++], 48, "%s", e->d_name);
        if (d) closedir(d);
        if (n) { snprintf(dir, cap, "%s", r.c_str()); return n; }
    }
    return 0;
}

static bool image_ext(const char* n)
{
    const char* e = strrchr(n, '.');
    return e && (!strcasecmp(e, ".png") || !strcasecmp(e, ".jpg") || !strcasecmp(e, ".jpeg") || !strcasecmp(e, ".bmp") ||
                 !strcasecmp(e, ".tga") || !strcasecmp(e, ".qoi"));
}

static bool load_rgb(const std::string& p, Image* img)
{
    *img = LoadImage(p.c_str());
    if (!img->data) { fprintf(stderr, "decode image %s failed\n", p.c_str()); return false; }
    ImageFormat(img, PIXELFORMAT_UNCOMPRESSED_R8G8B8);
    return true;
}

static void usage(void)
{
    fprintf(stderr, "Usage: ffmpeg-studio --rife -0 in0 -1 in1 -o out [-s timestep] | -i in-dir -o out-dir [-n frames] [-f %%08d.png]\n"
                    "       [-m model] [-g gpu|-1] [-x] [-z] [-u]\n");
}

extern "C" int ffs_rife_main(int argc, char** argv)
{
    std::string in0, in1, in, out, model = "rife-v4.6", pattern = "%08d.png";
    int numframe = 0, gpu = -2; float timestep = 0.5f; bool tta = false, tta_t = false, uhd = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&](void) -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "-0") in0 = val(); else if (a == "-1") in1 = val(); else if (a == "-i") in = val(); else if (a == "-o") out = val();
        else if (a == "-n") numframe = atoi(val()); else if (a == "-s") timestep = (float)atof(val()); else if (a == "-m") model = val();
        else if (a == "-g") gpu = atoi(val()); else if (a == "-f") pattern = val(); else if (a == "-x") tta = true; else if (a == "-z") tta_t = true;
        else if (a == "-u") uhd = true; else if (a == "-j" || a == "-v") { if (a == "-j") val(); }
        else if (a == "-h") { usage(); return 0; }
        else { usage(); return 1; }
    }
    if (out.empty() || (in.empty() && (in0.empty() || in1.empty()))) { usage(); return 1; }
    std::string md = resolve_model(model);
    if (md.empty()) { fprintf(stderr, "model %s not found (put the model folder in ~/.local/share/ffmpeg-studio/models)\n", model.c_str()); return 1; }
    std::string base = md.substr(md.rfind('/') + 1);
    bool v2 = base.find("rife-v2") != std::string::npos || base.find("rife-v3") != std::string::npos;
    bool v4 = base.find("rife-v4") != std::string::npos;
    if (!v4 && (numframe != 0 || timestep != 0.5f)) { fprintf(stderr, "only rife-v4 model support custom numframe and timestep\n"); return 1; }
    if (pattern.find('%') == std::string::npos) { fprintf(stderr, "invalid pattern\n"); return 1; }
    std::string fmt = pattern.substr(pattern.rfind('.') + 1);
    std::string pat = pattern.substr(0, pattern.rfind('.'));
    if (fmt != "png") { fprintf(stderr, "invalid format (built-in engine writes png)\n"); return 1; }

    std::vector<std::string> a0, a1, outs; std::vector<float> ts;
    if (!in.empty()) {
        if (!is_dir(in) || !is_dir(out)) { fprintf(stderr, "inputpath and outputpath must be directory at the same time\n"); return 1; }
        std::vector<std::string> names;
        DIR* d = opendir(in.c_str());
        for (struct dirent* e; d && (e = readdir(d));) if (e->d_name[0] != '.' && image_ext(e->d_name)) names.push_back(e->d_name);
        if (d) closedir(d);
        std::sort(names.begin(), names.end());
        int count = (int)names.size();
        if (count < 2) { fprintf(stderr, "need at least 2 input frames\n"); return 1; }
        if (numframe == 0) numframe = count * 2;
        double scale = (double)count / numframe;
        for (int i = 0; i < numframe; i++) {    /* upstream's mapping: output i sits at i*scale on the input timeline */
            float fx = (float)(i * scale); int sx = (int)floor(fx); fx -= sx;
            if (sx < 0) { sx = 0; fx = 0.f; }
            if (sx >= count - 1) { sx = count - 2; fx = 1.f; }
            char tmp[256]; snprintf(tmp, sizeof tmp, pat.c_str(), i + 1);
            a0.push_back(in + "/" + names[sx]); a1.push_back(in + "/" + names[sx + 1]);
            outs.push_back(out + "/" + tmp + "." + fmt); ts.push_back(fx);
        }
    } else {
        if (timestep <= 0.f || timestep >= 1.f) { fprintf(stderr, "invalid timestep argument, must be 0~1\n"); return 1; }
        a0.push_back(in0); a1.push_back(in1); outs.push_back(out); ts.push_back(timestep);
    }
    SetTraceLogLevel(LOG_WARNING);

    ncnn::create_gpu_instance();
    int ng = ncnn::get_gpu_count();
    if (gpu == -2) gpu = ng > 0 ? ncnn::get_default_gpu_index() : -1;
    if (gpu < -1 || gpu >= ng) { fprintf(stderr, "invalid gpu device\n"); ncnn::destroy_gpu_instance(); return 1; }
    int rc = 0;
    {
        RIFE rife(gpu, tta, tta_t, uhd, gpu == -1 ? 4 : 1, v2, v4);
        if (rife.load(md) != 0) { fprintf(stderr, "cannot load model %s\n", md.c_str()); rc = 1; }
        std::string c0, c1; Image i0 = {}, i1 = {};
        for (size_t k = 0; k < outs.size() && rc == 0; k++) {
            if (a0[k] != c0) { if (i0.data) UnloadImage(i0); if (!load_rgb(a0[k], &i0)) { rc = 1; break; } c0 = a0[k]; }
            if (a1[k] != c1) { if (i1.data) UnloadImage(i1); if (!load_rgb(a1[k], &i1)) { rc = 1; break; } c1 = a1[k]; }
            if (i0.width != i1.width || i0.height != i1.height) { fprintf(stderr, "frame sizes differ\n"); rc = 1; break; }
            Image o = {};
            if (ts[k] == 0.f || ts[k] == 1.f) o = ImageCopy(ts[k] == 0.f ? i0 : i1);   /* exact source frames: copy */
            else {
                ncnn::Mat m0(i0.width, i0.height, i0.data, (size_t)3, 3), m1(i1.width, i1.height, i1.data, (size_t)3, 3);
                ncnn::Mat mo(i0.width, i0.height, (size_t)3, 3);
                if (rife.process(m0, m1, ts[k], mo) != 0) { fprintf(stderr, "rife process failed\n"); rc = 1; break; }
                o = ImageCopy(Image{ mo.data, mo.w, mo.h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8 });
            }
            std::string part = outs[k] + ".part.png";
            bool ok = ExportImage(o, part.c_str()) && rename(part.c_str(), outs[k].c_str()) == 0;
            UnloadImage(o);
            if (!ok) { unlink(part.c_str()); fprintf(stderr, "encode image %s failed\n", outs[k].c_str()); rc = 1; break; }
            fprintf(stderr, "%s %s %f -> %s done\n", a0[k].c_str(), a1[k].c_str(), ts[k], outs[k].c_str());
        }
        if (i0.data) UnloadImage(i0);
        if (i1.data) UnloadImage(i1);
    }
    ncnn::destroy_gpu_instance();
    return rc;
}
