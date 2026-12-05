package org.renut.android;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Set;

/** Edits only the runtime cvars exposed by the Android settings screen. */
final class RuntimeOptions {
    private static final String GAME_LANGUAGE = "renut_game_language";

    /** XLanguage IDs supported by the game ROM, with names shown in their own language. */
    enum GameLanguage {
        ENGLISH(1, "English", null),
        JAPANESE(2, "日本語", "japanese"),
        GERMAN(3, "Deutsch", "german"),
        FRENCH(4, "Français", "french"),
        SPANISH(5, "Español", "spanish"),
        ITALIAN(6, "Italiano", "italian"),
        KOREAN(7, "한국어", "korean"),
        TRADITIONAL_CHINESE(8, "繁體中文", "tradchinese"),
        POLISH(11, "Polski", "polish"),
        RUSSIAN(12, "Русский", "russian"),
        SWEDISH(13, "Svenska", "swedish"),
        NORWEGIAN(15, "Norsk", "norwegian"),
        DUTCH(16, "Nederlands", "dutch"),
        SIMPLIFIED_CHINESE(17, "简体中文", "simpchinese");

        final String label;
        final String id;
        final String loctextDir;

        GameLanguage(int id, String label, String loctextDir) {
            this.id = Integer.toString(id);
            this.label = label;
            this.loctextDir = loctextDir;
        }

        static GameLanguage fromId(String id) {
            // RexGlue reserves ID 10 for backward compatibility.
            if ("10".equals(id)) return SIMPLIFIED_CHINESE;
            for (GameLanguage language : values()) if (language.id.equals(id)) return language;
            return null;
        }
    }

    /** Languages present in the imported ROM's loctext folder, or the full ROM set when not yet imported. */
    static List<GameLanguage> availableGameLanguages(Context context) {
        File loctext = activeLoctextDir(context);
        if (loctext == null) return Arrays.asList(GameLanguage.values());
        File[] children = loctext.listFiles();
        if (children == null) return Arrays.asList(GameLanguage.values());
        List<GameLanguage> available = new ArrayList<>();
        for (GameLanguage language : GameLanguage.values()) {
            if (language.loctextDir == null) {
                available.add(language);
                continue;
            }
            for (File child : children) {
                if (child.isDirectory() && child.getName().equalsIgnoreCase(language.loctextDir)) {
                    String[] files = child.list();
                    if (files != null && files.length > 0) available.add(language);
                    break;
                }
            }
        }
        return available.isEmpty() ? Collections.singletonList(GameLanguage.ENGLISH) : available;
    }

    private static File activeLoctextDir(Context context) {
        File active = new File(context.getFilesDir(), "active-game.txt");
        if (!active.isFile()) return null;
        try {
            String name = new String(Files.readAllBytes(active.toPath()), StandardCharsets.UTF_8).trim();
            if (name.isEmpty()) return null;
            File gameDir = new File(context.getFilesDir(), name);
            File[] entries = gameDir.listFiles();
            if (entries == null) return null;
            for (File entry : entries) {
                if (entry.isDirectory() && entry.getName().equalsIgnoreCase("loctext")) return entry;
            }
        } catch (IOException ignored) {}
        return null;
    }

    static GameLanguage gameLanguage(Context context) {
        GameLanguage language = GameLanguage.fromId(get(context, GAME_LANGUAGE, ""));
        if (language == null) return GameLanguage.ENGLISH;
        return availableGameLanguages(context).contains(language) ? language : GameLanguage.ENGLISH;
    }

    static void setGameLanguage(Context context, GameLanguage language) throws IOException {
        set(context, GAME_LANGUAGE, language.id);
    }

    /** The cheats of cheats.cpp: a master switch, one flag per cheat and Banjo's outfit. */
    static final String CHEATS = "renut_cheats";
    static final String[] CHEAT_FLAGS = {
        "renut_cheat_infinite_health", "renut_cheat_infinite_fuel_ammo", "renut_cheat_infinite_parts",
        "renut_cheat_no_timer", "renut_cheat_no_notes_spent", "renut_cheat_vehicles_anywhere",
        "renut_cheat_extended_build_range", "renut_cheat_super_punch"};
    static final String CHEAT_SKIN = "renut_cheat_banjo_skin";
    static final String[] SKINS = {"default", "robot", "tuxedo"};
    /** 0 full, 1 half, 2 quarter: how far the world's textures are reduced (gpu). */
    static final String TEXTURE_QUALITY = "renut_plume_texture_quality";
    /** 0 full, 1 medium, 2 low: how many small shadow casters are left out (gpu). */
    static final String SHADOW_QUALITY = "renut_plume_shadow_quality";
    /** 0 full, 1 three quarters, 2 half: the resolution the scene is drawn at (gpu). */
    static final String INTERNAL_RESOLUTION = "renut_plume_internal_resolution";
    /** SGSR2 on the scene (gpu/targets/upscale.cpp): 0 off, 1 quality, 2 balanced, 3 performance; followed live. */
    static final String UPSCALER = "renut_plume_sgsr2";
    /** The values of the upscaler's choices, in the order they are shown: off, performance, balanced, quality. */
    static final String[] UPSCALER_VALUES = {"0", "3", "2", "1"};
    /** The internal resolution's choices, largest first: 1440p, 1080p, 900p, 720p (the game's), 540p, 360p. */
    static final String[] RESOLUTION_VALUES = {"5", "4", "3", "0", "1", "2"};
    static final int[] RESOLUTION_LABELS = {R.string.internal_resolution_1440p, R.string.internal_resolution_1080p,
        R.string.internal_resolution_900p, R.string.internal_resolution_full, R.string.internal_resolution_three_quarters,
        R.string.internal_resolution_half};
    /** The position of a saved internal resolution among the choices (the game's 720p when unknown). */
    static int resolutionIndex(String value) {
        int index = java.util.Arrays.asList(RESOLUTION_VALUES).indexOf(value);
        return index < 0 ? 3 : index;
    }
    /** The position of a saved upscaler value among the choices (off when unknown). */
    static int upscalerIndex(String value) {
        int index = java.util.Arrays.asList(UPSCALER_VALUES).indexOf(value);
        return index < 0 ? 0 : index;
    }
    /** The shape the game renders at: 16:9 (its own), a wider ratio, or "device" (the surface's); read at start. */
    static final String ASPECT_RATIO = "renut_aspect_ratio";
    static final String[] ASPECT_RATIOS = {"16:9", "18:9", "19.5:9", "20:9", "21:9", "device"};
    /** The vertical field of view, in percent of the game's own; followed live. */
    static final String FIELD_OF_VIEW = "renut_field_of_view";
    static final String[] FIELDS_OF_VIEW = {"100", "110", "120", "130", "140", "150"};

    /** How far models keep their detailed meshes (guest/lod.cpp); 1x is the game's; followed live. */
    static final String LOD_DISTANCE = "renut_lod_distance";
    static final String[] LOD_DISTANCES = {"0.5x", "1x", "2x", "4x", "Max"};
    /** How far the level's grass is drawn (guest/lod.cpp); 1x is the game's, Off draws none; followed live. */
    static final String GRASS_DISTANCE = "renut_grass_distance";
    static final String[] GRASS_DISTANCES = {"Off", "0.5x", "1x", "2x", "4x", "8x"};

    /** The water reflections (gpu/targets/targets.cpp): Off, Half, the game's size or twice it; followed live. */
    static final String REFLECTIONS = "renut_reflection_resolution";
    static final String[] REFLECTION_LEVELS = {"Off", "Half", "Game", "2x"};

    /** A reflection level's label. */
    static String reflectionLabel(Context context, String value) {
        switch (value) {
            case "Off": return context.getString(R.string.reflections_off);
            case "Half": return context.getString(R.string.reflections_half);
            case "Game": return context.getString(R.string.field_of_view_original);
            default: return value;
        }
    }

    /** A detail or grass distance's label: the game's own, Max, Off, or its multiple. */
    static String distanceLabel(Context context, String value) {
        switch (value) {
            case "1x": return context.getString(R.string.field_of_view_original);
            case "Max": return context.getString(R.string.lod_distance_max);
            case "Off": return context.getString(R.string.grass_distance_off);
            default: return value;
        }
    }

    /** A field of view's label: the game's own, or its percentage. */
    static String fieldOfViewLabel(Context context, String value) {
        return value.equals("100") ? context.getString(R.string.field_of_view_original) : value + "%";
    }

    /** The whole display's shape in landscape, as "N:9" (one decimal at most): what "device" gives on this phone. */
    static String deviceRatioLabel(android.app.Activity activity) {
        int width, height;
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            android.graphics.Rect bounds = activity.getWindowManager().getMaximumWindowMetrics().getBounds();
            width = bounds.width();
            height = bounds.height();
        } else {
            android.util.DisplayMetrics metrics = new android.util.DisplayMetrics();
            activity.getWindowManager().getDefaultDisplay().getRealMetrics(metrics);
            width = metrics.widthPixels;
            height = metrics.heightPixels;
        }
        int longSide = Math.max(width, height), shortSide = Math.min(width, height);
        if (shortSide <= 0) return "16:9";
        double ninths = Math.round(longSide * 90.0 / shortSide) / 10.0;
        return (ninths == Math.rint(ninths) ? Long.toString(Math.round(ninths)) : Double.toString(ninths)) + ":9";
    }
    /** 1 (off), 2, 4, 8 or 16: the most anisotropic filtering a texture fetch gets (gpu); default 4. */
    static final String ANISO = "renut_plume_aniso_max";
    /** The values the aniso option takes, in the order of its levels. */
    static final int[] ANISO_VALUES = {1, 2, 4, 8, 16};
    static final int ANISO_DEFAULT_LEVEL = 2;

    /** The saved aniso option as the position of its level (the nearest at or below a value written by hand). */
    static int anisoLevel(String value) {
        int parsed;
        try { parsed = Integer.parseInt(value.trim()); } catch (NumberFormatException e) { return ANISO_DEFAULT_LEVEL; }
        int level = 0;
        for (int i = 0; i < ANISO_VALUES.length; i++) if (ANISO_VALUES[i] <= parsed) level = i;
        return level;
    }
    /** 0 off, 1 2x, 2 4x: the samples of the scene's single band (gpu); read when the game starts. */
    static final String MSAA = "renut_msaa";
    /** Draw the game without its bloom (gpu); followed live. */
    static final String NO_BLOOM = "renut_plume_no_bloom";
    /** Write the runtime's log to a file of Documents/renut at each start (LogStorage). */
    static final String LOG_TO_FILE = "renut_log_to_file";
    /** Write the app's logcat to a file of Documents/renut while the game runs (LogStorage). */
    static final String LOGCAT = "renut_logcat_capture";

    /**
     * The frame rate the game is held to (frame_pacing.h): 30 is its own, 31-240 a rate of the
     * player's choosing, 0 unlimited.
     */
    static final String FPS_TARGET = "renut_fps_target";
    /** Present through the display's vertical sync (FIFO); off asks for immediate presentation. On by default. */
    static final String VSYNC = "renut_plume_vsync";
    /** The switch the slider replaced; still read from an older renut.toml. */
    private static final String LEGACY_UNCAP_FPS = "renut_plume_uncap_fps";
    static final int FPS_ORIGINAL = 30, FPS_MIN = 30, FPS_MAX = 240, FPS_STEP = 5, FPS_UNLIMITED = 0;
    /** The slider's positions: 30, 35 ... 240, then "unlimited" at the end (so 0..SLIDER_UNLIMITED). */
    static final int SLIDER_UNLIMITED = (FPS_MAX - FPS_MIN) / FPS_STEP + 1;

    /** The frame rate at a slider position. */
    static int fpsFromSlider(int position) {
        if (position >= SLIDER_UNLIMITED) return FPS_UNLIMITED;
        return FPS_MIN + Math.max(0, position) * FPS_STEP;
    }

    /** The slider position of a frame rate (the nearest step; 0 is the end of the bar). */
    static int sliderFromFps(int fps) {
        if (fps <= 0) return SLIDER_UNLIMITED;
        return Math.min(SLIDER_UNLIMITED - 1, Math.max(0, Math.round((fps - FPS_MIN) / (float) FPS_STEP)));
    }

    /** The saved frame-rate target; an old "unlock FPS" switch that was on reads as unlimited. */
    static int fpsTarget(Context context) {
        String value = get(context, FPS_TARGET, "");
        if (!value.isEmpty()) {
            try {
                int fps = Integer.parseInt(value);
                return fps <= 0 ? FPS_UNLIMITED : Math.min(FPS_MAX, Math.max(FPS_MIN, fps));
            } catch (NumberFormatException ignored) { }
        }
        return "true".equals(get(context, LEGACY_UNCAP_FPS, "false")) ? FPS_UNLIMITED : FPS_ORIGINAL;
    }

    private static final Set<String> BOOLEANS = new java.util.HashSet<>(java.util.Arrays.asList(
        LEGACY_UNCAP_FPS, "renut_plume_no_shadows", NO_BLOOM, "renut_adpf", "renut_plume_vsync", CHEATS, LOG_TO_FILE, LOGCAT));
    static {
        BOOLEANS.addAll(java.util.Arrays.asList(CHEAT_FLAGS));
    }
    private static final Set<String> LEVELS = Set.of("trace", "debug", "info", "warn", "error", "critical", "off");

    private RuntimeOptions() {}

    static String get(Context context, String key, String fallback) {
        try {
            for (String line : Files.readAllLines(config(context).toPath(), StandardCharsets.UTF_8)) {
                String trimmed = line.trim();
                if (trimmed.startsWith("#")) continue;
                if (key.equals(GAME_LANGUAGE) && trimmed.startsWith("[")) break;
                int equal = trimmed.indexOf('=');
                if (equal < 0 || !trimmed.substring(0, equal).trim().equals(key)) continue;
                String value = trimmed.substring(equal + 1).trim();
                int comment = value.indexOf('#');
                if (comment >= 0) value = value.substring(0, comment).trim();
                if (value.length() >= 2 && value.startsWith("\"") && value.endsWith("\""))
                    value = value.substring(1, value.length() - 1);
                return value;
            }
        } catch (IOException ignored) { }
        return fallback;
    }

    static void set(Context context, String key, String value) throws IOException {
        boolean text = key.equals("log_level") || key.equals(CHEAT_SKIN) || key.equals(ASPECT_RATIO)
            || key.equals(LOD_DISTANCE) || key.equals(GRASS_DISTANCE) || key.equals(REFLECTIONS);
        boolean fps = false;
        if (key.equals(FPS_TARGET)) {
            try {
                int parsed = Integer.parseInt(value);
                fps = parsed == FPS_UNLIMITED || parsed >= FPS_MIN && parsed <= FPS_MAX;
            } catch (NumberFormatException ignored) { }
        }
        if (!(fps || key.equals(GAME_LANGUAGE) && GameLanguage.fromId(value) != null
            || BOOLEANS.contains(key) && (value.equals("true") || value.equals("false"))
            || key.equals("log_level") && LEVELS.contains(value)
            || key.equals(UPSCALER) && java.util.Arrays.asList(UPSCALER_VALUES).contains(value)
            || key.equals(ANISO) && java.util.Arrays.stream(ANISO_VALUES).anyMatch(v -> Integer.toString(v).equals(value))
            || key.equals(INTERNAL_RESOLUTION) && java.util.Arrays.asList(RESOLUTION_VALUES).contains(value)
            || (key.equals(TEXTURE_QUALITY) || key.equals(SHADOW_QUALITY) || key.equals(MSAA))
                && (value.equals("0") || value.equals("1") || value.equals("2"))
            || key.equals(CHEAT_SKIN) && java.util.Arrays.asList(SKINS).contains(value)
            || key.equals(ASPECT_RATIO) && java.util.Arrays.asList(ASPECT_RATIOS).contains(value)
            || key.equals(FIELD_OF_VIEW) && java.util.Arrays.asList(FIELDS_OF_VIEW).contains(value)
            || key.equals(LOD_DISTANCE) && java.util.Arrays.asList(LOD_DISTANCES).contains(value)
            || key.equals(GRASS_DISTANCE) && java.util.Arrays.asList(GRASS_DISTANCES).contains(value)
            || key.equals(REFLECTIONS) && java.util.Arrays.asList(REFLECTION_LEVELS).contains(value)))
            throw new IllegalArgumentException("Opção inválida: " + key);
        File file = config(context);
        List<String> lines = file.isFile()
            ? new ArrayList<>(Files.readAllLines(file.toPath(), StandardCharsets.UTF_8)) : new ArrayList<>();
        String assignment = key + " = " + (text ? "\"" + value + "\"" : value);
        boolean found = false;
        int i = 0;
        for (; i < lines.size(); i++) {
            String trimmed = lines.get(i).trim();
            if (trimmed.startsWith("#")) continue;
            if (key.equals(GAME_LANGUAGE) && trimmed.startsWith("[")) break;
            int equal = trimmed.indexOf('=');
            if (equal < 0 || !trimmed.substring(0, equal).trim().equals(key)) continue;
            if (!found) { lines.set(i, assignment); found = true; }
            else { lines.remove(i--); }
        }
        if (!found) lines.add(i, assignment);
        File temporary = new File(file.getParentFile(), file.getName() + ".tmp");
        Files.write(temporary.toPath(), lines, StandardCharsets.UTF_8);
        try { Files.move(temporary.toPath(), file.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING); }
        catch (java.nio.file.AtomicMoveNotSupportedException ignored) {
            Files.move(temporary.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
        // The slider has the last word: an old switch left on would turn 30 into unlimited.
        if (key.equals(FPS_TARGET) && !"false".equals(get(context, LEGACY_UNCAP_FPS, "false"))) {
            set(context, LEGACY_UNCAP_FPS, "false");
        }
    }

    private static File config(Context context) { return LogStorage.configFile(context); }
}
