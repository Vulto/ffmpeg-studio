/* FFmpeg Studio — native C23 + raylib edition. Entry point, frame loop, settings. */
#include "app.h"
#include "assets.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

App app;

static char cfg_dir[PATH_MAX];

const char *config_dir(void) { return cfg_dir; }

static void config_paths(void)
{
    const char *x = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (x && *x) snprintf(cfg_dir, sizeof cfg_dir, "%s/ffmpeg-studio", x);
    else snprintf(cfg_dir, sizeof cfg_dir, "%s/.config/ffmpeg-studio", home ? home : "/tmp");
}

static char legacy_ws[PATH_MAX];   /* workspace= of an older settings.ini (no longer a setting) */

void settings_load(void)
{
    app.dark = true;
    app.terminal_open = true;
    app.show_minimap = true;
    app.ui_scale = 1.f;
    job_options_default(&app.opt);
    char p[PATH_MAX + 32]; snprintf(p, sizeof p, "%s/settings.ini", cfg_dir);
    FILE *f = fopen(p, "r");
    if (!f) return;
    char line[PATH_MAX + 64];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char *eq = strchr(line, '='); if (!eq) continue;
        *eq = 0; const char *k = line, *v = eq + 1;
        if (!strcmp(k, "theme")) app.dark = strcmp(v, "light") != 0;
        else if (!strcmp(k, "terminal_open")) app.terminal_open = atoi(v);
        else if (!strcmp(k, "workspace") && *v) str_copy(legacy_ws, sizeof legacy_ws, v);   /* old versions: see main() */
        else if (!strcmp(k, "nav_mode")) app.nav_mode = atoi(v);
        else if (!strcmp(k, "minimap")) app.show_minimap = atoi(v);
        else if (!strcmp(k, "loop_videos")) app.loop_videos = atoi(v);
        else if (!strcmp(k, "shelf")) app.shelf_open = atoi(v);
        else if (!strcmp(k, "gallery")) app.gallery_open = atoi(v);
        else if (!strcmp(k, "gallery_cols")) app.gallery_cols = atoi(v);
        else if (!strcmp(k, "generate")) app.gen_open = atoi(v);
        else if (!strcmp(k, "start_compact")) app.start_compact = atoi(v);
        else if (!strcmp(k, "ui_scale")) {
            char *end = nullptr; float s = strtof(v, &end);
            if (end != v) app.ui_scale = ui_snap_scale(s);
        }
    }
    fclose(f);
}

void settings_save(void)
{
    ensure_dir(cfg_dir);
    char p[PATH_MAX + 32]; snprintf(p, sizeof p, "%s/settings.ini", cfg_dir);
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "theme=%s\nterminal_open=%d\nnav_mode=%d\nminimap=%d\nloop_videos=%d\nshelf=%d\ngallery=%d\ngallery_cols=%d\ngenerate=%d\nstart_compact=%d\nui_scale=%.2f\n",
            app.dark ? "dark" : "light", app.terminal_open, app.nav_mode, app.show_minimap, app.loop_videos,
            app.shelf_open, app.gallery_open, app.gallery_cols, app.gen_open, app.start_compact,
            ui_snap_scale(app.ui_scale > 0 ? app.ui_scale : 1.f));
    fclose(f);
}

static void import_paths(char **paths, int n, Vector2 at)
{
    media_import_queue(paths, n, at.x, at.y);
}

/* files given on the command line / dropped on the start screen wait for a project */
static char **pending; static int npending;
static void pending_add(char **paths, int n)
{
    pending = realloc(pending, sizeof *pending * (size_t)(npending + n));
    for (int i = 0; i < n; i++) pending[npending++] = strdup(paths[i]);
}

int main(int argc, char **argv)
{
#if FFS_BUILTIN_FFMPEG
    /* the built-in ffmpeg engine (FFmpeg's fftools linked into this binary): the video tools run
     * `ffmpeg-studio --ffmpeg …` (proc.c), so no external ffmpeg program is needed */
    if (argc > 1 && !strcmp(argv[1], "--ffmpeg")) { argv[1] = "ffmpeg"; return ffs_ffmpeg_main(argc - 1, argv + 1); }
#if FFS_NCNN
    /* Real-ESRGAN built in (src/ai): `ffmpeg-studio --realesrgan …`, same options as realesrgan-ncnn-vulkan */
    if (argc > 1 && !strcmp(argv[1], "--realesrgan")) { argv[1] = "realesrgan-ncnn-vulkan"; return ffs_realesrgan_main(argc - 1, argv + 1); }
    if (argc > 1 && !strcmp(argv[1], "--rife")) { argv[1] = "rife-ncnn-vulkan"; return ffs_rife_main(argc - 1, argv + 1); }
#endif
#endif
    signal(SIGPIPE, SIG_IGN);
    /* `ffmpeg-studio --download-models [realesrgan] [rife-v4.6 …]`: fetch AI models ahead of time (same pinned
     * URLs and SHA-256 checks as the first-use download) — e.g. before going offline. No name = Real-ESRGAN + rife-v4.6 */
    if (argc > 1 && !strcmp(argv[1], "--download-models")) {
        const char *def[] = { "realesrgan", "rife-v4.6" };
        int n = argc > 2 ? argc - 2 : 2, fails = 0;
        for (int i = 0; i < n; i++) {
            const char *m = argc > 2 ? argv[i + 2] : def[i];
            char err[1024];
            fprintf(stderr, "%s → %s … ", m, models_cache_dir());
            int rc = !strcmp(m, "realesrgan") ? models_fetch_esr(nullptr, err, sizeof err) : models_fetch_rife(nullptr, m, err, sizeof err);
            fprintf(stderr, rc == 0 ? "ok (SHA-256 verified)\n" : "failed: %s\n", err);
            fails += rc != 0;
        }
        return fails;
    }
    config_paths();
    settings_load();
    recent_load();
    if (legacy_ws[0]) {   /* the workspace concept is gone: its projects become recent projects, the key is dropped */
        project_add_legacy_recents(legacy_ws);
        settings_save();
    }
    if (getenv("FFSTUDIO_THEME")) app.dark = strcmp(getenv("FFSTUDIO_THEME"), "light") != 0;
    if (getenv("FFSTUDIO_UI_SCALE")) app.ui_scale = ui_snap_scale(strtof(getenv("FFSTUDIO_UI_SCALE"), nullptr));

    SetTraceLogLevel(LOG_ERROR);
    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_MSAA_4X_HINT | FLAG_VSYNC_HINT);
    int w = 1440, h = 900;
    if (getenv("FFSTUDIO_SIZE")) sscanf(getenv("FFSTUDIO_SIZE"), "%dx%d", &w, &h);
    InitWindow(w, h, "FFmpeg Studio");
    {   /* window / taskbar icon: Nerd Fonts nf-linux-ffmpeg (U+F384). Must be RGBA8, after InitWindow. */
        Image icon = LoadImageFromMemory(".png", app_icon_png, app_icon_png_len);
        if (icon.data) {
            ImageFormat(&icon, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            SetWindowIcon(icon);
            UnloadImage(icon);
        }
    }
    SetWindowMinSize(900, 560);
    SetExitKey(KEY_NULL);
    SetTargetFPS(60);
    theme_apply(app.dark);
    fonts_load();
    icons_load();
    if (getenv("FFSTUDIO_SETTINGS")) app.settings_open = true;
    media_init();
    jobs_init();
    terminal_init();
    /* the selftest never downloads models unless a test asks for it (models.c) */
    if (argc > 2 && !strcmp(argv[1], "--selftest")) setenv("FFS_NO_MODEL_DOWNLOAD", "1", 0);
    job_submit(job_new(JOB_HEALTH, "Health"));

    if (argc > 2 && !strcmp(argv[1], "--selftest")) {
        int fails = selftest_run(argv[2]);
        jobs_shutdown(); media_shutdown(); icons_unload(); fonts_unload(); CloseWindow();
        return fails;
    }
    if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        printf("usage: ffmpeg-studio [media files... | project.ffsproj]\n       ffmpeg-studio --selftest DIR\n"
               "       ffmpeg-studio --download-models [realesrgan] [rife-v4.6 ...]\n");
        CloseWindow();
        return 0;
    }

    float shelf_w = app.shelf_open ? SHELF_W : 0;
    view.rect = (Rectangle){ shelf_w, 0, (float)w - shelf_w - (TERMINAL_SHOWN ? TERMINAL_WIDTH : 0), (float)h };
    char real[PATH_MAX];
    if (argc == 2 && !strcmp(path_ext(argv[1]), ".ffsproj") && realpath(argv[1], real)) project_open(real);
    else {
        if (argc > 1) pending_add(argv + 1, argc - 1);   /* imported into the project picked on the start screen */
        if (!getenv("FFSTUDIO_NO_START")) start_show(true);
    }
    window_title_update();
    shelf_scan();
    tray_init();
    {   /* _NET_WM_ICON on the main window (GLFW's SetWindowIcon can leave it empty). */
        Image icon = LoadImageFromMemory(".png", app_icon_png, app_icon_png_len);
        if (icon.data) {
            ImageFormat(&icon, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            tray_apply_window_icon(&icon);
            UnloadImage(icon);
        }
    }

    bool waiting = false;
    int idle_frames = 0;
    const char *shot = getenv("FFSTUDIO_SCREENSHOT");
    int shot_frames = shot ? atoi(getenv("FFSTUDIO_SCREENSHOT_FRAMES") ? getenv("FFSTUDIO_SCREENSHOT_FRAMES") : "90") : 0;
    int frame = 0;

    bool was_hidden = false;
    while (!WindowShouldClose() && !app.quit) {
        tray_poll();
        /* glfwHideWindow + event-waiting both stop the loop from seeing
         * tray clicks (EndDrawing waits on GLFW's X connection, not ours,
         * and swapping an unmapped window can block). When hidden, skip
         * the draw and wait on the tray fd. When the tray is up, don't
         * EnableEventWaiting; idle by waiting on the tray fd instead. */
        media_poll();
        audio_poll();
        player_poll();
        jobs_poll();
        import_poll();
        bool hidden = IsWindowHidden();
        if (was_hidden && !hidden) idle_frames = 0;   /* just shown: redraw */
        was_hidden = hidden;
        if (hidden && !shot) {
            PollInputEvents();
            tray_wait(0.05);
            continue;
        }
        ui_begin();

        float sw = (float)GetScreenWidth(), sh = (float)GetScreenHeight();
        float shw = app.shelf_open ? SHELF_W : 0;
        float gw = app.gen_open && !app.start_open && !app.gallery_open ? GEN_W : 0;   /* Generate panel */
        view.rect = (Rectangle){ shw, 0, sw - shw - (TERMINAL_SHOWN ? TERMINAL_WIDTH : 0) - gw, sh };

        if (npending && app.project_dir[0] && !app.start_open) {
            import_paths(pending, npending, canvas_center_flow());
            for (int i = 0; i < npending; i++) free(pending[i]);
            npending = 0;
        }
        if (IsFileDropped() && app.start_open) {
            FilePathList fl = LoadDroppedFiles();
            pending_add(fl.paths, (int)fl.count);
            app_notice(false, "%u file(s) will be added to the project you open or create.", fl.count);
            UnloadDroppedFiles(fl);
        }
        if (IsFileDropped()) {
            FilePathList fl = LoadDroppedFiles();
            Vector2 at = screen_to_flow(GetMousePosition());
            if (!CheckCollisionPointRec(GetMousePosition(), view.rect)) at = canvas_center_flow();
            import_paths(fl.paths, (int)fl.count, at);
            UnloadDroppedFiles(fl);
        }

        /* global shortcuts */
        bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
        bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
        bool proj = app.project_dir[0] && !app.start_open;
        if (ctrl && !shift && key_pressed(KEY_O) && !app.start_open) load_media_open();
        if (ctrl && !shift && key_pressed(KEY_N) && !ui.focus && !app.browser_open && !project_delete_dialog_open()
            && !project_create_dialog_open() && !key_dialog_is_open()) project_create_prompt();
        if (ctrl && shift && key_pressed(KEY_O) && !app.browser_open) start_show(true);
        if (ctrl && key_pressed(KEY_S) && !ui.focus && proj) { if (shift) browser_open(4); else project_save_current(); }
#if FFS_TERMINAL
        if (ctrl && key_pressed(KEY_GRAVE)) { app.terminal_open = !app.terminal_open; settings_save(); }
#endif
        if (ctrl && key_pressed(KEY_Q)) app.quit = true;
        if (ctrl && (key_pressed(KEY_EQUAL) || key_pressed(KEY_KP_ADD))) { ui_set_scale(app.ui_scale + UI_SCALE_STEP); settings_save(); }
        if (ctrl && (key_pressed(KEY_MINUS) || key_pressed(KEY_KP_SUBTRACT))) { ui_set_scale(app.ui_scale - UI_SCALE_STEP); settings_save(); }
        if (ctrl && (key_pressed(KEY_ZERO) || key_pressed(KEY_KP_0))) { ui_set_scale(1.f); settings_save(); }
        if (key_pressed(KEY_F11)) ToggleFullscreen();
        if (!ctrl && !ui.focus && !app.browser_open && !app.start_open && key_pressed(KEY_G)) shelf_gallery_toggle();
        if (!ctrl && !ui.focus && !app.browser_open && !app.start_open && !app.gallery_open && !key_dialog_is_open() && key_pressed(KEY_I)) gen_toggle();

        BeginDrawing();
        ClearBackground(T.canvas_bg);
        canvas_update_and_draw();
        empty_canvas_draw();
        node_toolbar_draw();
        hud_draw();
        gen_panel_draw();       /* Generate (Grok Imagine), right of the canvas */
#if FFS_TERMINAL
        if (app.terminal_open && !app.gallery_open) terminal_draw((Rectangle){ sw - TERMINAL_WIDTH, 0, TERMINAL_WIDTH, sh });
#endif
        shelf_gallery_draw();   /* full-window gallery over everything (G) */
        start_draw();           /* start screen: create / open / projects */
        hud_overlay_draw();
        menus_draw();
        browser_draw();
        project_delete_dialog_draw();
        project_create_dialog_draw();
        key_dialog_draw();
        ui_end();
        /* decide before EndDrawing(): it is EndDrawing() that blocks when event waiting is on */
        bool active = ui.busy || jobs_running() || media_pending() > 0 || import_busy() || IsWindowResized() || shot;
        /* go idle only after a couple of quiet frames, so the final state is presented
         * even by drivers that show a swap one frame late (e.g. llvmpipe under Xvfb) */
        idle_frames = active ? 0 : idle_frames + 1;
        if (active && waiting) { DisableEventWaiting(); waiting = false; }
        else if (idle_frames >= 3 && !waiting && !tray_active()) { EnableEventWaiting(); waiting = true; }
        else if (idle_frames >= 3 && tray_active() && waiting) { DisableEventWaiting(); waiting = false; }
        EndDrawing();
        if (!active && idle_frames >= 3 && tray_active() && !shot) tray_wait(0.15);

        frame++;
        if (shot && frame >= shot_frames && !jobs_running() && media_pending() == 0 && !import_busy()) {
            TakeScreenshot(shot);
            break;
        }

    }

    project_autosave();
    settings_save();
    import_shutdown();
    audio_shutdown();
    jobs_shutdown();
    media_shutdown();
    icons_unload();
    fonts_unload();
    tray_shutdown();
    CloseWindow();
    return 0;
}
