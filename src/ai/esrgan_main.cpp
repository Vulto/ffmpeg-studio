// `ffmpeg-studio --realesrgan …`: Real-ESRGAN built into the binary (ncnn, Vulkan loaded at run time).
// Same options and stderr output as realesrgan-ncnn-vulkan (MIT), so presets.c drives it exactly like the
// old external program — in its own process (this binary again), which keeps GPU resets and stalls
// isolated from the UI and lets the watchdog kill a stuck run.
#include <dirent.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "gpu.h"
#include "realesrgan.h"

extern "C" {
#include "raylib.h"
const char* models_cache_dir(void);
}

static void usage(void)
{
    fprintf(stderr, "Usage: ffmpeg-studio --realesrgan -i in -o out [-n model] [-s scale] [-t tile] [-g gpu] [-m models-dir] [-x] [-f png]\n");
}

static bool is_dir(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
static bool is_file(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }

/* model folder: -m, $FFS_MODELS, our data/cache folders, then where realesrgan-ncnn-vulkan packages put them */
static std::string find_models(const char* m, const std::string& name)
{
    std::vector<std::string> c;
    if (m && *m) c.push_back(m);
    if (const char* e = getenv("FFS_MODELS")) if (*e) c.push_back(e);
    const char* home = getenv("HOME");
    const char* xd = getenv("XDG_DATA_HOME");
    if (xd && *xd) c.push_back(std::string(xd) + "/ffmpeg-studio/models");
    if (home) c.push_back(std::string(home) + "/.local/share/ffmpeg-studio/models");
    c.push_back(models_cache_dir());   /* downloaded on first use (src/models.c) */
    char exe[4096]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) { exe[n] = 0; std::string d(exe); d = d.substr(0, d.rfind('/')); c.push_back(d + "/models"); }
    c.push_back("/usr/share/realesrgan-ncnn-vulkan/models");
    c.push_back("/usr/local/share/realesrgan-ncnn-vulkan/models");
    c.push_back("/opt/realesrgan-ncnn-vulkan/models");
    for (auto& d : c) if (is_file(d + "/" + name + ".param") && is_file(d + "/" + name + ".bin")) return d;
    return "";
}

extern "C" bool ffs_esr_models_dir(const char* name, char* out, size_t cap)
{
    std::string d = find_models(nullptr, name);
    if (d.empty()) return false;
    snprintf(out, cap, "%s", d.c_str());
    return true;
}

static bool has_alpha(int f)
{
    return f == PIXELFORMAT_UNCOMPRESSED_GRAY_ALPHA || f == PIXELFORMAT_UNCOMPRESSED_R5G5B5A1 || f == PIXELFORMAT_UNCOMPRESSED_R4G4B4A4 ||
           f == PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 || f == PIXELFORMAT_UNCOMPRESSED_R32G32B32A32 || f == PIXELFORMAT_UNCOMPRESSED_R16G16B16A16;
}

static bool upscale_one(const RealESRGAN& esr, int scale, const std::string& in, const std::string& out)
{
    Image img = LoadImage(in.c_str());
    if (!img.data) { fprintf(stderr, "decode image %s failed\n", in.c_str()); return false; }
    int c = has_alpha(img.format) ? 4 : 3;
    ImageFormat(&img, c == 4 ? PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 : PIXELFORMAT_UNCOMPRESSED_R8G8B8);
    ncnn::Mat inm(img.width, img.height, img.data, (size_t)c, c);
    ncnn::Mat outm(img.width * scale, img.height * scale, (size_t)c, c);
    int rc = esr.process(inm, outm);
    bool ok = false;
    if (rc == 0) {
        Image o = { outm.data, outm.w, outm.h, 1, c == 4 ? PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 : PIXELFORMAT_UNCOMPRESSED_R8G8B8 };
        std::string part = out + ".part.png";
        ok = ExportImage(o, part.c_str()) && rename(part.c_str(), out.c_str()) == 0;
        if (!ok) { unlink(part.c_str()); fprintf(stderr, "encode image %s failed\n", out.c_str()); }
        else fprintf(stderr, "%s -> %s done\n", in.c_str(), out.c_str());
    }
    UnloadImage(img);
    return ok;
}

static bool image_ext(const char* n)
{
    const char* e = strrchr(n, '.');
    return e && (!strcasecmp(e, ".png") || !strcasecmp(e, ".jpg") || !strcasecmp(e, ".jpeg") || !strcasecmp(e, ".bmp") ||
                 !strcasecmp(e, ".tga") || !strcasecmp(e, ".qoi"));
}

extern "C" int ffs_realesrgan_main(int argc, char** argv)
{
    std::string in, out, model = "realesr-animevideov3", fmt = "png";
    const char* mdir = nullptr;
    int scale = 4, tile = 0, gpu = -1; bool tta = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&](void) -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "-i") in = val(); else if (a == "-o") out = val(); else if (a == "-n") model = val();
        else if (a == "-s") scale = atoi(val()); else if (a == "-t") tile = atoi(val()); else if (a == "-g") gpu = atoi(val());
        else if (a == "-m") mdir = val(); else if (a == "-f") fmt = val(); else if (a == "-x") tta = true;
        else if (a == "-j" || a == "-v") { if (a == "-j") val(); }
        else if (a == "-h") { usage(); return 0; }
        else { usage(); return 1; }
    }
    if (in.empty() || out.empty()) { usage(); return 1; }
    if (fmt != "png") { fprintf(stderr, "invalid format argument (built-in engine writes png)\n"); return 1; }
    if (scale < 2 || scale > 4) { fprintf(stderr, "invalid scale argument\n"); return 1; }
    std::string name = model, base = model;
    if (model.find("realesr-animevideov3") != std::string::npos) name = model + "-x" + std::to_string(scale);
    else if (scale != 4) { fprintf(stderr, "%s only does x4; using x4\n", model.c_str()); scale = 4; }
    std::string md = find_models(mdir, name);
    if (md.empty()) { fprintf(stderr, "model %s not found (put %s.param/.bin in ~/.local/share/ffmpeg-studio/models)\n", name.c_str(), name.c_str()); return 1; }
    SetTraceLogLevel(LOG_WARNING);

    ncnn::create_gpu_instance();
    int n = ncnn::get_gpu_count();
    if (gpu < 0) gpu = ncnn::get_default_gpu_index();
    if (n == 0 || gpu >= n) { fprintf(stderr, "invalid gpu device\n"); ncnn::destroy_gpu_instance(); return 1; }
    if (tile <= 0) {
        uint32_t heap = ncnn::get_gpu_device(gpu)->get_heap_budget();
        tile = heap > 1900 ? 200 : heap > 550 ? 100 : heap > 190 ? 64 : 32;
    }
    int rc = 0;
    {
        RealESRGAN esr(gpu, tta);
        if (esr.load(md + "/" + name + ".param", md + "/" + name + ".bin") != 0) {
            fprintf(stderr, "cannot load model %s from %s\n", name.c_str(), md.c_str());
            rc = 1;
        } else {
            esr.scale = scale; esr.tilesize = tile; esr.prepadding = 10;
            if (is_dir(in)) {
                if (!is_dir(out)) { fprintf(stderr, "inputpath and outputpath must be either file or directory at the same time\n"); rc = 1; }
                else {
                    std::vector<std::string> names;
                    DIR* d = opendir(in.c_str());
                    for (struct dirent* e; d && (e = readdir(d));) if (e->d_name[0] != '.' && image_ext(e->d_name)) names.push_back(e->d_name);
                    if (d) closedir(d);
                    std::sort(names.begin(), names.end());
                    for (auto& f : names) {
                        std::string stem = f.substr(0, f.rfind('.'));
                        if (!upscale_one(esr, scale, in + "/" + f, out + "/" + stem + ".png")) { rc = 1; break; }
                    }
                }
            } else if (!upscale_one(esr, scale, in, out)) rc = 1;
        }
    }
    ncnn::destroy_gpu_instance();
    return rc;
}
