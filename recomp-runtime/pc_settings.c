/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "pc_settings.h"
#include "button_config.h"
#include "controller_names.h"
#include "input_model.h"
#include "kernel_abi.h"
#include "runner_assets.h"
#include "jukebox.h"
#include "utf8_text.h"

#include <stdio.h>
#include <string.h>

/* The game's Options menu (frontend_options_menu_update, 0x11cfc0) keeps a
   cursor per depth at 0xdf4ac8, the depth at 0xdf4ad4 and the page at 0xdf4ad8.
   Page 0 is the top list: Game Settings, Audio, Language, Controller, Video,
   Warning and Exit, each a sprite of group 3 (spOption) drawn by 0x95a70 at
   x 0xf0, the selected one also as a glow sprite at x 0xf6. 0x11ac90 gives
   each page's row count. The other pages are drawn from per-page tables
   indexed by page (0x67af00/0x67af50 reset a page's layout on enter/leave,
   0x67afa0 draws it entering, 0x67aff0 draws it leaving, 0x67b040 draws it
   shown) through 0x91440 (labels), 0x93270 (values) and 0x90f00
   (cursor), which read the page's layout records (0x90ad0), labels and value
   text (0x910a0 and 0x91370) and row count.

   PC SETTINGS is page 19, which no table uses. The main menu's PC SETTINGS
   entry (menu_quit.c) enters Options (its mode, 0xa) and asks for it; the
   first update then opens page 19 without the top list, and leaving it
   leaves Options for the main menu as the top list's back does. Its settings
   are grouped in categories: a list of them on the left, where the top list
   would be, and the chosen one's settings on the right. The game's labels
   (0x91440) draw at one x, so the category list's text moves left as it is
   drawn (0x978e0). Its text is runner text (runner_assets.c). The Controller page's Rebind row and the Button
   Config screen it opens are button_config.c.

   The Jukebox (jukebox.c) is page 19 too: the per-page tables hold 20 pages,
   so there is no page 20. The main menu's JUKEBOX entry opens it the same
   way. Its labels, values and help line are written into guest buffers each
   frame from jukebox.c's text. */
enum {
    PC_PAGE = 19,
    PC_ROWS = RECOMP_PC_SETTING_COUNT,
    CATEGORIES = 6,
    CONTROLLERS = CATEGORIES - 1,  /* the category of the controller rows */
    PORTS = RECOMP_INPUT_PORT_COUNT,
    PORT_ROW = PC_ROWS,            /* the controller rows stand in the setting list after the settings */
    REBIND_ROW_PC = PORT_ROW + PORTS, /* opens Button Config from PC SETTINGS -> Controllers */
    PORT_TEXT = 32,                /* UTF-16 units per controller row label or value buffer */
    SHOWN = 7,                     /* the most settings a category holds */
    CATEGORY_X = 0x24,             /* the category bars' x; the settings' are at 0x10a */
    LABEL_X = 0x1d4,               /* where 0x91440 right-aligns a label, 0xca past its bar */
    NO_CURSOR = 0xffffu,           /* a cursor no row matches: the list is not in use */
    VALUE_KIND = 0x7e00,           /* 0x910a0 keys for each row's values, outside its 1-28 */

    CURSORS = 0x00df4ac8u,
    MENU_STATE = 0x00df4ad0u,
    DEPTH = 0x00df4ad4u,
    PAGE = 0x00df4ad8u,
    PAGE_RESET_ENTER = 0x0067af00u, /* options_draw (0x95a70) enter reset */
    PAGE_RESET_LEAVE = 0x0067af50u, /* options_draw leave reset (same reset fn) */
    PAGE_DRAW_ENTER = 0x0067afa0u,  /* options_draw enter draw (flag 0) */
    PAGE_DRAW_LEAVE = 0x0067aff0u,  /* options_draw leave draw (flag 1) */
    PAGE_DRAW_SHOWN = 0x0067b040u,  /* options_draw steady shown draw (flag 0) */
    LAYOUT_TEMPLATE = 0x0067a540u, /* page 8's layout */

    OPTIONS_INIT = 0x0011afd0u,
    OPTIONS_UPDATE = 0x0011cfc0u,
    ROW_COUNT = 0x0011ac90u,
    ROW_COUNT_ALIAS = 0x0011ad10u,
    OPTIONS_DRAW = 0x00095a70u,
    SPRITE = 0x00097830u,
    HELP = 0x00091560u,
    PAGE_LAYOUT = 0x00090ad0u,
    PAGE_TEXT = 0x000910a0u,
    VALUE_TEXT = 0x00091370u,
    PAGE_CURSOR = 0x00090f00u,
    TEXT_DRAW = 0x000978e0u,       /* (text, x, y, layer, fade, brightness, align, scale) */

    /* Page 19's entries: lookup keys, never read as memory. */
    PC_RESET = 0x03fffff0u,
    PC_DRAW_LEAVE = 0x03fffff4u,
    PC_DRAW = 0x03fffff8u,

    JB_ROWS = RECOMP_JUKEBOX_ROWS,
    JB_TEXT = 64,                  /* UTF-16 units per label or value buffer */
    JB_HELP = 160,

    SCREEN_WIDTH = 0x008783b8u,    /* u16, the menus' width */
};

/* A page layout is a record per row (x 0x10a), then one per row with a value
   (x 0x1e0), then a zero word; the cursor (0x90f00) walks and animates all of
   them. */
enum { LAYOUT_RECORDS = 2u * SHOWN };

extern void sub_0011AFD0(void);
extern void sub_0011CFC0(void);
extern void sub_0011AC90(void);
extern void sub_0011AD10(void);
extern void sub_0011B8D0(void);
extern void sub_0011BCA0(void);
extern void sub_0011BDA0(void);
extern void sub_0011B9F0(void);
extern void sub_00134950(void);
extern void sub_00020A70(void);
extern void sub_000212E0(void);
extern void sub_00095A70(void);
extern void sub_00097830(void);
extern void sub_00091560(void);
extern void sub_00090AD0(void);
extern void sub_000910A0(void);
extern void sub_00091370(void);
extern void sub_00091440(void);
extern void sub_00093270(void);
extern void sub_00090F00(void);
extern void sub_000978E0(void);

/* ---- Text ------------------------------------------------------------ */

#define COUNT(list) (sizeof (list) / sizeof (list)[0])
static const uint8_t CHOICES[PC_ROWS] = {COUNT(RECOMP_PC_HEIGHTS), COUNT(RECOMP_PC_SAMPLES), 2u,
    COUNT(RECOMP_PC_SHARPNESS), 2u, 2u, COUNT(RECOMP_PC_SCREENS), 3u, 2u, 2u, 2u, 2u, 2u, 2u, 2u, 18u, 4u, 4u, 2u, 3u,
    101u, 101u, 101u, 2u, 2u, 2u, 2u, 10u, 2u, 4u, COUNT(RECOMP_PC_FPS_VALUES)};
static const bool ALWAYS_LIVE[PC_ROWS] = {
    [RECOMP_PC_UNLOCKS] = true, [RECOMP_PC_CPU_COSTUMES] = true, [RECOMP_PC_FREE_CAMERA] = true,
    [RECOMP_PC_DEDICATION] = true, [RECOMP_PC_LIFE_BAR] = true, [RECOMP_PC_FIGHT_HUD] = true,
    [RECOMP_PC_HIT_VOICES] = true, [RECOMP_PC_KO_REPLAY] = true, [RECOMP_PC_LIGHTING] = true,
    [RECOMP_PC_MUSIC_VOLUME] = true, [RECOMP_PC_EFFECTS_VOLUME] = true, [RECOMP_PC_VOICE_VOLUME] = true,
    [RECOMP_PC_NETPLAY_STATS] = true,
    [RECOMP_PC_FRAME_DATA] = true,
    [RECOMP_PC_HOLD_FEEDBACK] = true,
    [RECOMP_PC_JUKEBOX_TOAST] = true,
    [RECOMP_PC_NETPLAY_DELAY] = true,
    [RECOMP_PC_REMEMBER_PICKS] = true,
    [RECOMP_PC_KEYBOARD_PORT] = true,
    [RECOMP_PC_FPS] = true,
};
/* Each category's settings, in the order shown; -1 ends a short one. */
static const int8_t CATEGORY_SETTINGS[CATEGORIES][SHOWN] = {
    {RECOMP_PC_DISPLAY_MODE, RECOMP_PC_RESOLUTION, RECOMP_PC_SCREEN, RECOMP_PC_RENDERER, RECOMP_PC_VRR,
     RECOMP_PC_FPS, -1},
    {RECOMP_PC_MSAA, RECOMP_PC_SMAA, RECOMP_PC_SHARPEN, RECOMP_PC_AO, RECOMP_PC_LIGHTING, -1, -1},
    {RECOMP_PC_AUDIO, RECOMP_PC_MUSIC_VOLUME, RECOMP_PC_EFFECTS_VOLUME, RECOMP_PC_VOICE_VOLUME,
     RECOMP_PC_HIT_VOICES, RECOMP_PC_JUKEBOX_TOAST, -1},
    {RECOMP_PC_UNLOCKS, RECOMP_PC_CPU_COSTUMES, RECOMP_PC_FREE_CAMERA, RECOMP_PC_KO_REPLAY, RECOMP_PC_INTRO,
     RECOMP_PC_DEDICATION, RECOMP_PC_REMEMBER_PICKS},
    {RECOMP_PC_LIFE_BAR, RECOMP_PC_FIGHT_HUD, RECOMP_PC_NETPLAY_STATS, RECOMP_PC_FRAME_DATA,
     RECOMP_PC_HOLD_FEEDBACK, RECOMP_PC_NETPLAY_DELAY, -1},
    {PORT_ROW, PORT_ROW + 1, PORT_ROW + 2, PORT_ROW + 3, RECOMP_PC_KEYBOARD_PORT, REBIND_ROW_PC, -1},
};
static bool live[PC_ROWS], after_online[PC_ROWS];
enum { MAX_CHOICES = 18, HELP_NOW = 0, HELP_NEXT = 1, HELP_LEAVE = 2, HELPS = 3 };

typedef struct Language {
    const recomp_utf16 *rows[PC_ROWS];
    const recomp_utf16 *values[PC_ROWS][MAX_CHOICES];
    const recomp_utf16 *help[HELPS];
    const recomp_utf16 *categories[CATEGORIES];
    const recomp_utf16 *category_help[CATEGORIES];
    const recomp_utf16 *devices[3]; /* what a controller row shows: Keyboard, None, Controller */
} Language;

/* The labels of RECOMP_PC_HEIGHTS, RECOMP_PC_SAMPLES, RECOMP_PC_SHARPNESS and
   RECOMP_PC_SCREENS. */
#define RESOLUTIONS u"480p", u"720p", u"1080p", u"1440p", u"4K"
#define SAMPLES(off) off, u"2x", u"4x", u"8x"
#define SHARPEN(off, low, medium, high) off, low, medium, high
#define SHAPES(wide) u"4:3", u"16:9", u"16:10", wide, u"32:9"
#define RENDERERS u"Direct3D 11", u"Vulkan", u"Direct3D 12"
#define NETPLAY_DELAYS(auto_label) auto_label, u"0 F", u"1 F", u"2 F", u"3 F", u"4 F", u"5 F", u"6 F", u"7 F", u"8 F"
#define PLAYER_PORTS u"P1", u"P2", u"P3", u"P4"
#define FPS_LABELS u"60 fps", u"120 fps", u"180 fps", u"240 fps"

/* English, French, German, Italian and Spanish; Japanese shows English. */
static const Language LANGUAGES[5] = {
    {{u"Resolution", u"MSAA", u"SMAA", u"Sharpening", u"Ambient Occlusion", u"Lighting", u"Screen", u"Renderer", u"VRR", u"Audio Output",
      u"Intro Movies", u"Unlocks", u"CPU Costumes", u"Free Camera", u"Dedication",
      u"Life Bar", u"Fight HUD", u"Hit Voices", u"KO Replay", u"Display Mode",
      u"Music Volume", u"S.E. Volume", u"Voice Volume", u"Netplay Stats", u"Frame Data", u"Hold Feedback", u"Jukebox Toast",
      u"Input Delay", u"Remember Picks", u"Keyboard", u"Frame Rate"},
     {{RESOLUTIONS}, {SAMPLES(u"Off")}, {u"Off", u"On"}, {SHARPEN(u"Off", u"Low", u"Medium", u"High")}, {u"Off", u"On"}, {u"Original", u"Per-pixel"},
      {SHAPES(u"21:9")}, {RENDERERS},
      {u"Off", u"On"}, {u"Stereo", u"5.1 Surround"}, {u"Play", u"Skip"}, {u"Everything", u"Earn"},
      {u"Default", u"Random"}, {u"Off", u"On"}, {u"Show", u"Hide"},
      {u"Default", u"Red", u"Orange", u"Gold", u"Yellow", u"Lime", u"Green", u"Teal", u"Cyan",
       u"Sky Blue", u"Blue", u"Indigo", u"Purple", u"Magenta", u"Pink", u"White", u"Silver", u"Custom"}, {u"Original", u"Damage", u"Stun Meter", u"Both"}, {u"Off", u"Quiet", u"Normal", u"Loud"}, {u"Original", u"Dynamic"}, {u"Windowed", u"Borderless", u"Fullscreen"},
      {0}, {0}, {0}, {u"Off", u"On"}, {u"Off", u"On"}, {u"Off", u"On"}, {u"Off", u"On"},
      {NETPLAY_DELAYS(u"Auto")}, {u"Off", u"On"}, {PLAYER_PORTS}, {FPS_LABELS}},
     {u"Takes effect immediately.",
      u"Takes effect the next time the game starts.",
      u"Takes effect when you leave DOA ONLINE."},
     {u"Display", u"Graphics", u"Audio", u"Gameplay", u"HUD", u"Controllers"},
     {u"Display mode, resolution, screen shape, renderer, VRR and frame rate.",
      u"Anti-aliasing, sharpening, ambient occlusion and lighting.",
      u"Audio output, volumes, hit voices and the Jukebox toast.",
      u"Unlocks, CPU costumes, free camera, KO replay, intro, dedication and remembered picks.",
      u"Life bar colour, fight HUD, netplay stats, frame data, hold feedback and input delay.",
      u"Connected controllers, keyboard player port and button rebinding."},
     {u"Keyboard", u"None", u"Controller"}},
    {{u"R\u00e9solution", u"MSAA", u"SMAA", u"Nettet\u00e9", u"Occlusion ambiante", u"\u00c9clairage", u"\u00c9cran", u"Rendu", u"VRR", u"Sortie audio",
      u"Vid\u00e9os d'intro", u"D\u00e9blocages", u"Costumes CPU", u"Cam\u00e9ra libre", u"D\u00e9dicace",
      u"Barre de vie", u"Affichage combat", u"Voix des coups", u"Replay K.O.", u"Mode d'affichage",
      u"Volume musique", u"Volume effets", u"Volume voix", u"Stats r\u00e9seau", u"Donn\u00e9es d'images", u"Retour des contres", u"Info Jukebox",
      u"D\u00e9lai d'entr\u00e9e", u"M\u00e9moriser choix", u"Clavier", u"Images par seconde"},
     {{RESOLUTIONS}, {SAMPLES(u"Non")}, {u"Non", u"Oui"}, {SHARPEN(u"Non", u"Faible", u"Moyenne", u"\u00c9lev\u00e9e")}, {u"Non", u"Oui"}, {u"Original", u"Par pixel"},
      {SHAPES(u"21:9")}, {RENDERERS},
      {u"Non", u"Oui"}, {u"St\u00e9r\u00e9o", u"5.1 Surround"}, {u"Lire", u"Passer"},
      {u"Tout", u"\u00c0 gagner"}, {u"Normaux", u"Al\u00e9atoires"}, {u"Non", u"Oui"}, {u"Afficher", u"Masquer"},
      {u"Normale", u"Rouge", u"Orange", u"Or", u"Jaune", u"Citron vert", u"Verte", u"Sarcelle", u"Cyan",
       u"Bleu ciel", u"Bleue", u"Indigo", u"Violette", u"Magenta", u"Rose", u"Blanche", u"Argent", u"Perso."}, {u"Original", u"D\u00e9g\u00e2ts", u"\u00c9tourdissement", u"Les deux"}, {u"Non", u"Faible", u"Normal", u"Fort"}, {u"Original", u"Dynamique"}, {u"Fen\u00eatr\u00e9", u"Sans bordure", u"Plein \u00e9cran"},
      {0}, {0}, {0}, {u"Non", u"Oui"}, {u"Non", u"Oui"}, {u"Non", u"Oui"}, {u"Non", u"Oui"},
      {NETPLAY_DELAYS(u"Auto")}, {u"Non", u"Oui"}, {PLAYER_PORTS}, {FPS_LABELS}},
     {u"Pris en compte imm\u00e9diatement.", u"Pris en compte au prochain lancement du jeu.",
      u"Pris en compte en quittant DOA ONLINE."},
     {u"Affichage", u"Graphismes", u"Audio", u"Jeu", u"Interface", u"Manettes"},
     {u"Mode d'affichage, r\u00e9solution, format, rendu, VRR et images par seconde.",
      u"Anticr\u00e9nelage, nettet\u00e9, occlusion ambiante et \u00e9clairage.",
      u"Sortie audio, volumes, voix des coups et info du Jukebox.",
      u"D\u00e9blocages, costumes CPU, cam\u00e9ra libre, replay K.O., intro, d\u00e9dicace et choix m\u00e9moris\u00e9s.",
      u"Couleur de la barre de vie, affichage du combat, statistiques r\u00e9seau, donn\u00e9es d'images, retour des contres et d\u00e9lai d'entr\u00e9e.",
      u"Manettes connect\u00e9es, port du clavier et r\u00e9assignation des boutons."},
     {u"Clavier", u"Aucune", u"Manette"}},
    {{u"Aufl\u00f6sung", u"MSAA", u"SMAA", u"Sch\u00e4rfe", u"Umgebungsverdeckung", u"Beleuchtung", u"Bildschirm", u"Renderer", u"VRR", u"Audioausgabe",
      u"Intro-Videos", u"Freischaltungen", u"CPU-Kost\u00fcme", u"Freie Kamera", u"Widmung",
      u"Lebensleiste", u"Kampfanzeige", u"Treffer-Stimmen", u"K.O.-Wiederholung", u"Anzeigemodus",
      u"Musiklautst\u00e4rke", u"Effektlautst\u00e4rke", u"Sprachlautst\u00e4rke", u"Netzwerk-Statistik", u"Frame-Daten", u"Konter-Feedback", u"Jukebox-Hinweis",
      u"Eingabeverz\u00f6gerung", u"Auswahl merken", u"Tastatur", u"Bildrate"},
     {{RESOLUTIONS}, {SAMPLES(u"Aus")}, {u"Aus", u"Ein"}, {SHARPEN(u"Aus", u"Niedrig", u"Mittel", u"Hoch")}, {u"Aus", u"Ein"}, {u"Original", u"Pro Pixel"},
      {SHAPES(u"21:9")}, {RENDERERS},
      {u"Aus", u"Ein"}, {u"Stereo", u"5.1 Surround"}, {u"Abspielen", u"\u00dcberspringen"},
      {u"Alles", u"Erspielen"}, {u"Standard", u"Zuf\u00e4llig"}, {u"Aus", u"Ein"}, {u"Anzeigen", u"Ausblenden"},
      {u"Standard", u"Rot", u"Orange", u"Gold", u"Gelb", u"Hellgr\u00fcn", u"Gr\u00fcn", u"Petrol", u"Cyan",
       u"Himmelblau", u"Blau", u"Indigo", u"Lila", u"Magenta", u"Rosa", u"Wei\u00df", u"Silber", u"Eigene"}, {u"Original", u"Schaden", u"Bet\u00e4ubung", u"Beides"}, {u"Aus", u"Leise", u"Normal", u"Laut"}, {u"Original", u"Dynamisch"}, {u"Fenster", u"Rahmenlos", u"Vollbild"},
      {0}, {0}, {0}, {u"Aus", u"Ein"}, {u"Aus", u"Ein"}, {u"Aus", u"Ein"}, {u"Aus", u"Ein"},
      {NETPLAY_DELAYS(u"Auto")}, {u"Aus", u"Ein"}, {PLAYER_PORTS}, {FPS_LABELS}},
     {u"Wirkt sofort.", u"Wirkt beim n\u00e4chsten Spielstart.",
      u"Wirkt beim Verlassen von DOA ONLINE."},
     {u"Anzeige", u"Grafik", u"Audio", u"Spiel", u"HUD", u"Controller"},
     {u"Anzeigemodus, Aufl\u00f6sung, Bildformat, Renderer, VRR und Bildrate.",
      u"Kantengl\u00e4ttung, Sch\u00e4rfe, Umgebungsverdeckung und Beleuchtung.",
      u"Audioausgabe, Lautst\u00e4rken, Treffer-Stimmen und Jukebox-Hinweis.",
      u"Freischaltungen, CPU-Kost\u00fcme, freie Kamera, K.O.-Wiederholung, Intro, Widmung und Auswahl merken.",
      u"Farbe der Lebensleiste, Kampfanzeige, Netzwerk-Statistik, Frame-Daten, Konter-Feedback und Eingabeverz\u00f6gerung.",
      u"Verbundene Controller, Tastatur-Spielerport und Tastenbelegung."},
     {u"Tastatur", u"Keine", u"Controller"}},
    {{u"Risoluzione", u"MSAA", u"SMAA", u"Nitidezza", u"Occlusione ambientale", u"Illuminazione", u"Schermo", u"Renderer", u"VRR", u"Uscita audio",
      u"Filmati iniziali", u"Sblocchi", u"Costumi CPU", u"Telecamera libera", u"Dedica",
      u"Barra vita", u"HUD combattimento", u"Voci dei colpi", u"Replay K.O.", u"Modalit\u00e0 schermo",
      u"Musica", u"Effetti", u"Voci", u"Statistiche rete", u"Dati frame", u"Feedback prese", u"Avviso Jukebox",
      u"Ritardo input", u"Ricorda scelte", u"Tastiera", u"Frequenza fotogrammi"},
     {{RESOLUTIONS}, {SAMPLES(u"No")}, {u"No", u"S\u00ec"}, {SHARPEN(u"No", u"Bassa", u"Media", u"Alta")}, {u"No", u"S\u00ec"}, {u"Originale", u"Per pixel"},
      {SHAPES(u"21:9")}, {RENDERERS},
      {u"No", u"S\u00ec"}, {u"Stereo", u"5.1 Surround"}, {u"Riproduci", u"Salta"},
      {u"Tutto", u"Da sbloccare"}, {u"Predefiniti", u"Casuali"}, {u"No", u"S\u00ec"}, {u"Mostra", u"Nascondi"},
      {u"Predefinita", u"Rossa", u"Arancione", u"Oro", u"Gialla", u"Lime", u"Verde", u"Verde acqua", u"Ciano",
       u"Azzurra", u"Blu", u"Indaco", u"Viola", u"Magenta", u"Rosa", u"Bianca", u"Argento", u"Personale"}, {u"Originale", u"Danni", u"Stordimento", u"Entrambi"}, {u"No", u"Basso", u"Normale", u"Alto"}, {u"Originale", u"Dinamico"}, {u"Finestra", u"Senza bordi", u"Schermo intero"},
      {0}, {0}, {0}, {u"No", u"S\u00ec"}, {u"No", u"S\u00ec"}, {u"No", u"S\u00ec"}, {u"No", u"S\u00ec"},
      {NETPLAY_DELAYS(u"Auto")}, {u"No", u"S\u00ec"}, {PLAYER_PORTS}, {FPS_LABELS}},
     {u"Effettivo immediatamente.",
      u"Effettivo al prossimo avvio del gioco.",
      u"Effettivo all'uscita da DOA ONLINE."},
     {u"Schermo", u"Grafica", u"Audio", u"Gioco", u"HUD", u"Controller"},
     {u"Modalit\u00e0 schermo, risoluzione, formato, renderer, VRR e fotogrammi.",
      u"Antialiasing, nitidezza, occlusione ambientale e illuminazione.",
      u"Uscita audio, volumi, voci dei colpi e avviso Jukebox.",
      u"Sblocchi, costumi CPU, telecamera libera, replay K.O., filmati, dedica e scelte ricordate.",
      u"Colore della barra vita, HUD combattimento, statistiche rete, dati frame, feedback prese e ritardo input.",
      u"Controller collegati, porta giocatore della tastiera e riassegnazione pulsanti."},
     {u"Tastiera", u"Nessuno", u"Controller"}},
    {{u"Resoluci\u00f3n", u"MSAA", u"SMAA", u"Nitidez", u"Oclusi\u00f3n ambiental", u"Iluminaci\u00f3n", u"Pantalla", u"Renderizador", u"VRR", u"Salida de audio",
      u"V\u00eddeos de inicio", u"Desbloqueos", u"Trajes CPU", u"C\u00e1mara libre", u"Dedicatoria",
      u"Barra de vida", u"HUD de combate", u"Voces de golpes", u"Repetici\u00f3n K.O.", u"Modo de pantalla",
      u"Volumen m\u00fasica", u"Volumen E.S.", u"Volumen voz", u"Estad\u00edsticas de red", u"Datos de fotogramas", u"Aviso de agarres", u"Aviso Jukebox",
      u"Retraso de entrada", u"Recordar selecci\u00f3n", u"Teclado", u"Fotogramas"},
     {{RESOLUTIONS}, {SAMPLES(u"No")}, {u"No", u"S\u00ed"}, {SHARPEN(u"No", u"Baja", u"Media", u"Alta")}, {u"No", u"S\u00ed"}, {u"Original", u"Por p\u00edxel"},
      {SHAPES(u"21:9")}, {RENDERERS},
      {u"No", u"S\u00ed"}, {u"Est\u00e9reo", u"5.1 Surround"}, {u"Reproducir", u"Saltar"},
      {u"Todo", u"Ganar"}, {u"Normales", u"Aleatorios"}, {u"No", u"S\u00ed"}, {u"Mostrar", u"Ocultar"},
      {u"Normal", u"Roja", u"Naranja", u"Oro", u"Amarilla", u"Lima", u"Verde", u"Verde azulado", u"Cian",
       u"Celeste", u"Azul", u"\u00cdndigo", u"Morada", u"Magenta", u"Rosa", u"Blanca", u"Plata", u"Propia"}, {u"Original", u"Da\u00f1o", u"Aturdimiento", u"Ambos"}, {u"No", u"Bajo", u"Normal", u"Alto"}, {u"Original", u"Din\u00e1mica"}, {u"Ventana", u"Sin bordes", u"Pantalla completa"},
      {0}, {0}, {0}, {u"No", u"S\u00ed"}, {u"No", u"S\u00ed"}, {u"No", u"S\u00ed"}, {u"No", u"S\u00ed"},
      {NETPLAY_DELAYS(u"Auto")}, {u"No", u"S\u00ed"}, {PLAYER_PORTS}, {FPS_LABELS}},
     {u"Se aplica de inmediato.",
      u"Se aplica la pr\u00f3xima vez que inicies el juego.",
      u"Se aplica al salir de DOA ONLINE."},
     {u"Pantalla", u"Gr\u00e1ficos", u"Audio", u"Juego", u"HUD", u"Mandos"},
     {u"Modo de pantalla, resoluci\u00f3n, formato, renderizador, VRR y fotogramas.",
      u"Antialiasing, nitidez, oclusi\u00f3n ambiental e iluminaci\u00f3n.",
      u"Salida de audio, vol\u00famenes, voces de golpes y aviso del Jukebox.",
      u"Desbloqueos, trajes CPU, c\u00e1mara libre, repetici\u00f3n K.O., inicio, dedicatoria y recordar selecci\u00f3n.",
      u"Color de la barra de vida, HUD de combate, estad\u00edsticas de red, datos de fotogramas, aviso de agarres y retraso de entrada.",
      u"Mandos conectados, puerto de jugador del teclado y reasignaci\u00f3n de botones."},
     {u"Teclado", u"Ninguno", u"Mando"}},
};

/* The game's language (0x212e0): Japanese, English, French, German, Italian, Spanish. */
static const Language *language_text(unsigned language)
{
    return &LANGUAGES[language >= 2u && language <= 5u ? language - 1u : 0u];
}

/* Message numbers from RECOMP_RUNNER_TEXT_PC: rows, then each row's values
   one after another, then the help lines, the categories and their help, and
   what a controller row shows when it has no name. */
enum {
    VALUE_COUNT = 5 + 4 + 2 + 4 + 2 + 2 + 5 + 3 + 2 + 2 + 2 + 2 + 2 + 2 + 2 + 18 + 4 + 4 + 2 + 3 + 2 + 2 + 2 + 2 + 10 + 2 + 4 + COUNT(RECOMP_PC_FPS_VALUES),
        /* CHOICES' sum, less the game's volumes, which have no messages */
    MSG_ROWS = 0, MSG_VALUES = PC_ROWS, MSG_HELP = MSG_VALUES + VALUE_COUNT,
    MSG_CATEGORIES = MSG_HELP + HELPS, MSG_CATEGORY_HELP = MSG_CATEGORIES + CATEGORIES,
    MSG_DEVICES = MSG_CATEGORY_HELP + CATEGORIES, MSG_COUNT = MSG_DEVICES + 3
};
_Static_assert(RECOMP_RUNNER_TEXT_PC + MSG_COUNT <= RECOMP_RUNNER_TEXT_BUTTON_CONFIG, "PC text stays below the next module's");

/* Music, S.E. and Voice are the game's own Options > Sound volumes: bytes of
   0 to 100 in the profile (g_profile_data + 0x1a, 0x1b, 0x1c), stepped by 1
   without wrapping and applied by game_music_volume_set (0xfd5d0),
   game_sfx_volume_set (0xfe8b0) and game_voice_volume_set (0xfe900), as
   frontend_options_sound_update (0x11bfc0) does. The page reads them each
   time, so it and the game's page always agree, and the profile saves them. */
enum { PROFILE = 0x0087cfa8u, PROFILE_VOLUMES = 0x1au, VOLUME_MAX = 100u, VOLUME_TEXT = 4u };
extern void sub_000FD5D0(void);
extern void sub_000FE8B0(void);
extern void sub_000FE900(void);

/* Which of the game's volumes a setting is (0 Music, 1 S.E., 2 Voice), or -1. */
static int game_volume(unsigned setting)
{
    switch (setting) {
    case RECOMP_PC_MUSIC_VOLUME: return 0;
    case RECOMP_PC_EFFECTS_VOLUME: return 1;
    case RECOMP_PC_VOICE_VOLUME: return 2;
    default: return -1;
    }
}

/* A setting's first value message. */
static unsigned value_message(unsigned setting)
{
    unsigned message = MSG_VALUES;
    for (unsigned i = 0u; i < setting; ++i) message += game_volume(i) >= 0 ? 0u : CHOICES[i];
    return message;
}

static const recomp_utf16 *message_text(const Language *text, unsigned message)
{
    if (message < MSG_VALUES) return text->rows[message - MSG_ROWS];
    if (message < MSG_HELP) {
        unsigned setting = 0u;
        while (setting + 1u < PC_ROWS && message >= value_message(setting + 1u)) ++setting;
        return text->values[setting][message - value_message(setting)];
    }
    if (message < MSG_CATEGORIES) return text->help[message - MSG_HELP];
    if (message < MSG_CATEGORY_HELP) return text->categories[message - MSG_CATEGORIES];
    if (message < MSG_DEVICES) return text->category_help[message - MSG_CATEGORY_HELP];
    return text->devices[message - MSG_DEVICES];
}

/* ---- State -------------------------------------------------------- */

static RecompPcSettingsHost host;
static uint32_t values;          /* guest u16 per setting: the choices */
static uint32_t shown;           /* guest u16 per shown row: its setting's choice */
static unsigned category;        /* the category whose settings page 19 shows */
static bool on_categories;       /* the cursor is in the category list, not the settings */
static bool drawing_categories;  /* 0x91440 is drawing the category list */
static uint32_t layout;          /* guest page layout: up to LAYOUT_RECORDS of 28 bytes, then 0 */
static uint32_t category_layout; /* the category list's row records, then 0 */
static uint32_t volume_text;     /* guest UTF-16 buffers: the game's three volumes */
static uint32_t probe;           /* a guest u16 that tells left from right */
static uint32_t empty_text;      /* guest UTF-16 NUL for action rows with no value */
static bool drawing_top;
static bool drawing_pc;          /* page 19's own draw is running */
static bool pc_requested;        /* the main menu's PC SETTINGS asked for page 19 */
static bool jukebox_mode;        /* page 19 shows the Jukebox, not PC Settings */
static bool titles_swapped;      /* Options' SETTINGS titles read JUKEBOX (jukebox_titles) */
static bool from_menu;           /* page 19 opened by the main menu: back leaves Options */
static bool quick;               /* page 19 shows over the paused fight */
static bool quick_dirty;         /* its rows changed: save on close */
static uint32_t jb_values;       /* guest u16 per Jukebox row: its choice */
static uint32_t jb_layout;       /* guest layout of the Jukebox's rows */
static uint32_t jb_labels, jb_texts, jb_help; /* guest UTF-16 buffers */
static uint32_t port_text;       /* guest UTF-16 buffers: PORTS labels, then PORTS values */

/* ---- Guest helpers -------------------------------------------------- */

static void set_arg(unsigned i, uint32_t value) { *recomp_memory_u32(recomp_runtime.registers.esp + 4u * i) = value; }
static uint16_t u16(uint32_t address) { return *recomp_memory_u16(address); }
static void set_u16(uint32_t address, uint16_t v) { *recomp_memory_u16(address) = v; }
static void set_u32(uint32_t address, uint32_t v) { *recomp_memory_u32(address) = v; }
static uint32_t call1(RecompFunction function, uint32_t a) { return kernel_call_lifted(function, &a, 1u); }
static void jukebox_titles(bool on);

static unsigned game_language(void) { return kernel_call_lifted(sub_000212E0, NULL, 0u) & 0xffu; }

/* A message's text in a language, and in the game's. */
static uint32_t text_in(unsigned language, unsigned message)
{
    uint32_t text = 0u;
    recomp_runner_text_lookup(RECOMP_RUNNER_TEXT_PC + message, language, &text);
    return text;
}
static uint32_t text_for(unsigned message) { return text_in(game_language(), message); }

static uint32_t put_text(uint32_t buffer, unsigned size, const char *text);

/* The profile byte behind one of the game's volumes, or 0 before a profile. */
static uint32_t volume_byte(int which)
{
    const uint32_t profile = *recomp_memory_u32(PROFILE);
    return profile != 0u ? profile + PROFILE_VOLUMES + (uint32_t)which : 0u;
}

/* The game's volumes into the page's choices. */
static void sync_volumes(void)
{
    for (unsigned setting = 0u; setting < PC_ROWS; ++setting) {
        const int which = game_volume(setting);
        const uint32_t at = which >= 0 ? volume_byte(which) : 0u;
        if (at == 0u) continue;
        const uint8_t level = *recomp_memory(at, 1u);
        set_u16(values + 2u * setting, level < VOLUME_MAX ? level : VOLUME_MAX);
    }
}

/* A changed choice: one of the game's volumes goes to its profile byte and
   its setter, as the game's page does; then the host hears of it. */
static void change(unsigned setting, uint16_t choice)
{
    const int which = game_volume(setting);
    const uint32_t at = which >= 0 ? volume_byte(which) : 0u;
    if (at != 0u) {
        static const RecompFunction SETTERS[3] = {sub_000FD5D0, sub_000FE8B0, sub_000FE900};
        *recomp_memory(at, 1u) = (uint8_t)choice;
        call1(SETTERS[which], choice);
    }
    if (host.changed != NULL) host.changed(setting, choice, host.context);
}

/* A row's value text: a volume's number, or the choice's message. */
static uint32_t value_for(unsigned language, unsigned setting, unsigned choice)
{
    const int which = game_volume(setting);
    if (which >= 0) {
        char number[VOLUME_TEXT];
        snprintf(number, sizeof number, "%u", choice < VOLUME_MAX ? choice : VOLUME_MAX);
        return put_text(volume_text + 2u * VOLUME_TEXT * (unsigned)which, VOLUME_TEXT, number);
    }
    return text_in(language, value_message(setting) + (choice < CHOICES[setting] ? choice : 0u));
}

/* ---- Install -------------------------------------------------------- */

unsigned recomp_pc_settings_choices(unsigned setting) { return setting < PC_ROWS ? CHOICES[setting] : 0u; }
bool recomp_pc_settings_applies_now(unsigned setting) { return setting < PC_ROWS && live[setting]; }
void recomp_pc_settings_set_live(unsigned setting, bool on) { if (setting < PC_ROWS) live[setting] = on; }
void recomp_pc_settings_set_after_online(unsigned setting, bool on) { if (setting < PC_ROWS) after_online[setting] = on; }
uint8_t recomp_pc_settings_choice(unsigned setting)
{
    return setting < PC_ROWS && values != 0u ? (uint8_t)u16(values + 2u * setting) : 0u;
}

/* The settings a category holds. */
static unsigned category_rows(unsigned which)
{
    unsigned rows = 0u;
    while (rows < SHOWN && CATEGORY_SETTINGS[which][rows] >= 0) {
        if (quick && CATEGORY_SETTINGS[which][rows] == REBIND_ROW_PC) break;
        ++rows;
    }
    return rows;
}

/* The rows 0x91440 and the others ask about: the list being drawn. */
static unsigned page_rows(void)
{
    return jukebox_mode ? JB_ROWS : drawing_categories ? CATEGORIES : category_rows(category);
}

/* The setting a shown row stands for, or -1. */
static int setting_at(unsigned row)
{
    return row < category_rows(category) ? CATEGORY_SETTINGS[category][row] : -1;
}

static void refresh_shown(void)
{
    sync_volumes();
    for (unsigned row = 0u; row < category_rows(category); ++row) {
        const int setting = setting_at(row);
        set_u16(shown + 2u * row, setting < PC_ROWS ? u16(values + 2u * (unsigned)setting) : 0u);
    }
}

/* The category's records, 26 apart, then the end word; also restarts the
   category list's slide. */
static void reset_layout(void)
{
    const unsigned rows = category_rows(category);
    for (unsigned record = 0u; record < 2u * rows; ++record) {
        const unsigned row = record % rows;
        const bool value = record >= rows;
        const uint32_t to = layout + 28u * record, at = (0x5du + 26u * row) << 16 | (value ? 0x1e0u : 0x10au);
        memcpy(recomp_memory(to, 28u), recomp_memory(LAYOUT_TEMPLATE + 28u * (value ? 4u : 0u), 28u), 28u);
        set_u32(to, at);
        set_u32(to + 4u, at);
        set_u32(to + 0xcu, 0u);
    }
    set_u32(layout + 28u * rows * 2u, 0u);
}

static void reset_category_layout(void)
{
    for (unsigned row = 0u; row < CATEGORIES; ++row) {
        const uint32_t to = category_layout + 28u * row, at = (0x5du + 26u * row) << 16 | CATEGORY_X;
        memcpy(recomp_memory(to, 28u), recomp_memory(LAYOUT_TEMPLATE, 28u), 28u);
        set_u32(to, at);
        set_u32(to + 4u, at);
        set_u32(to + 0xcu, 0u);
    }
    set_u32(category_layout + 28u * CATEGORIES, 0u);
}

static void reset_jb_layout(void)
{
    for (unsigned record = 0u; record < 2u * JB_ROWS; ++record) set_u32(jb_layout + record * 28u + 0xcu, 0u);
}

/* UTF-8 into a guest UTF-16 buffer of size units; returns it. */
static uint32_t put_text(uint32_t buffer, unsigned size, const char *text)
{
    unsigned n = 0u;
    while (*text != '\0' && n + 1u < size) {
        uint32_t value = recomp_utf8_next(&text);
        if (value > 0xffffu) {
            if (n + 2u >= size) break;
            value -= 0x10000u;
            set_u16(buffer + 2u * n++, (uint16_t)(0xd800u + (value >> 10)));
            value = 0xdc00u + (value & 0x3ffu);
        }
        set_u16(buffer + 2u * n++, (uint16_t)value);
    }
    set_u16(buffer + 2u * n, 0u);
    return buffer;
}

/* The controller rows: a player's label, and the name of what plays it. The
   game reads the text as it draws, and the buffers are cleared after, so
   the host's controllers never rest in guest memory. */
static uint32_t port_label(unsigned port)
{
    const char label[3] = {'P', (char)('1' + port), 0};
    return put_text(port_text + 2u * PORT_TEXT * port, PORT_TEXT, label);
}

static uint32_t port_value(unsigned port)
{
    char name[RECOMP_CONTROLLER_NAME_MAX + 1];
    const char *pad = host.pad_name != NULL ? host.pad_name(port, host.context) : NULL;
    if (pad != NULL && recomp_controller_name(pad, name))
        return put_text(port_text + 2u * PORT_TEXT * (PORTS + port), PORT_TEXT, name);
    const unsigned kb_port = values != 0u ? u16(values + 2u * RECOMP_PC_KEYBOARD_PORT) : 0u;
    return text_for(MSG_DEVICES + (pad != NULL ? 2u : port == kb_port ? 0u : 1u));
}

static void refresh_jukebox(void)
{
    for (unsigned row = 0u; row < JB_ROWS; ++row) set_u16(jb_values + 2u * row, (uint16_t)recomp_jukebox_choice(row));
}

void recomp_pc_settings_request_page(void) { pc_requested = true; }

/* ---- QUICK SETTINGS over the paused fight ----------------------------- */

static void play_sound(unsigned id)
{
    if (host.sound != NULL) host.sound(id);
}

bool recomp_pc_settings_quick_active(void) { return quick; }
void recomp_pc_settings_quick_close(void)
{
    if (quick && quick_dirty && host.closed != NULL) host.closed(host.context);
    quick = false;
    quick_dirty = false;
}

bool recomp_pc_settings_quick_open(void)
{
    if (values == 0u) return false;
    /* The main menu's Jukebox, left with Back, leaves the flag up until
       Options starts again; a fight can come first. */
    jukebox_mode = false;
    jukebox_titles(false);
    quick = true;
    quick_dirty = false;
    category = 0u;
    on_categories = true;
    set_u16(CURSORS + 2u, 0u);
    reset_layout();
    reset_category_layout();
    refresh_shown();
    fprintf(stderr, "recomp pc settings: quick page open\n");
    return true;
}

/* The page's input, as pc_input and category_input read the game's: up and
   down move (wrapping), right or confirm goes into a category, left and right
   step a setting (wrapping, but a volume stops at 0 and 100), and back goes out a level. The host's buttons are
   the pause menu's, from the pad of whoever paused, with the game's hold-repeat. */
void recomp_pc_settings_quick_input(void)
{
    if (!quick || host.buttons == NULL) return;
    const uint32_t pressed = host.buttons();
    uint16_t *cursor = recomp_memory_u16(CURSORS + 2u);
    const unsigned rows = on_categories ? CATEGORIES : category_rows(category);
    if (rows == 0u) return;
    if ((pressed & 0x10001u) != 0u) {
        *cursor = (uint16_t)((*cursor + rows - 1u) % rows);
        play_sound(0x23u);
    } else if ((pressed & 0x20002u) != 0u) {
        *cursor = (uint16_t)((*cursor + 1u) % rows);
        play_sound(0x23u);
    }
    if (*cursor >= rows) *cursor = 0u;
    if (on_categories) {
        if (*cursor != category) {
            category = *cursor;
            reset_layout();
            refresh_shown();
        }
        if ((pressed & 0x220u) != 0u) {
            if (host.closed != NULL && quick_dirty) host.closed(host.context);
            quick = false;
            quick_dirty = false;
            play_sound(0x29u);
        } else if ((pressed & 0x80008u) != 0u) {
            on_categories = false;
            *cursor = 0u;
            play_sound(0x23u);
        } else if ((pressed & 0x110u) != 0u) {
            on_categories = false;
            *cursor = 0u;
            play_sound(0x24u);
        }
        return;
    }
    if ((pressed & 0x220u) != 0u) {
        on_categories = true;
        *cursor = (uint16_t)category;
        play_sound(0x29u);
        return;
    }
    const int setting = setting_at(*cursor);
    if (setting < 0 || setting >= PC_ROWS) return; /* the controller rows only show */
    uint16_t *value = recomp_memory_u16(values + 2u * (unsigned)setting);
    const uint16_t before = *value;
    const bool volume = game_volume((unsigned)setting) >= 0; /* stops at 0 and 100, as the game's page does */
    if ((pressed & 0x40004u) != 0u)
        *value = volume ? (uint16_t)(*value > 0u ? *value - 1u : 0u)
                        : (uint16_t)((*value + CHOICES[setting] - 1u) % CHOICES[setting]);
    else if ((pressed & 0x80008u) != 0u)
        *value = volume ? (uint16_t)(*value < VOLUME_MAX ? *value + 1u : VOLUME_MAX)
                        : (uint16_t)((*value + 1u) % CHOICES[setting]);
    if (*value != before) {
        play_sound(0x23u);
        quick_dirty = true;
        change((unsigned)setting, *value);
    }
}

/* The page drawn with the pause menu's own plates and text (fight_menu.c), so
   it keeps the game's look over the frozen fight. */
void recomp_pc_settings_quick_draw(void)
{
    enum {
        CAT_W = 0xC80,        /* the category column's plate, 200 px */
        ROW_W = 0x17C0,       /* the settings column's plate, 380 px */
        GAP = 0x180,          /* between the columns, 24 px */
        ROW_H = 0x1a0,        /* its row height, 26 px */
        BAR_Y = 0xa90,
        TEXT_Y = 0xae0,
        TITLE_Y = 0x8f0,      /* the PAUSED plate */
        LEFT_TEXT = 0x640,    /* the category plate's middle */
        RIGHT_LABEL = 0x100,   /* a label starts 16 px in, and a value ends 16 px before the edge */
    };
    if (!quick) return;
    if (host.draw_plate == NULL || host.draw_title == NULL || host.draw_text == NULL ||
        host.draw_description == NULL)
        return;
    const unsigned language = game_language();
    const int cx = ((int)u16(SCREEN_WIDTH) >> 1) << 4;
    const int left_x = cx - (CAT_W + ROW_W + GAP) / 2;
    const int right_x = left_x + CAT_W + GAP;
    uint32_t string = 0u;
    if (recomp_runner_text_lookup(RECOMP_RUNNER_TEXT_FIGHT_QUICK, language, &string))
        host.draw_title(left_x + 0x10, TITLE_Y, CAT_W + GAP + ROW_W, string);

    drawing_pc = true;
    drawing_categories = true;
    for (unsigned row = 0u; row < CATEGORIES; ++row) {
        const bool chosen = on_categories && row == category;
        host.draw_plate(left_x, BAR_Y + (int)row * ROW_H, CAT_W, chosen);
        const uint32_t label = text_in(language, MSG_CATEGORIES + row);
        if (label != 0u)
            host.draw_text(label, left_x + LEFT_TEXT, TEXT_Y + (int)row * ROW_H, row == category, 1u);
    }
    drawing_categories = false;
    const unsigned rows = page_rows();
    const uint16_t cursor = u16(CURSORS + 2u);
    for (unsigned row = 0u; row < rows; ++row) {
        const bool chosen = !on_categories && row == cursor;
        host.draw_plate(right_x, BAR_Y + (int)row * ROW_H, ROW_W, chosen);
        const int setting = setting_at(row);
        if (setting < 0) continue;
        uint32_t label, value;
        if (setting >= PORT_ROW && setting < PORT_ROW + PORTS) {
            const unsigned port = (unsigned)(setting - PORT_ROW);
            label = port_label(port);
            value = port_value(port);
        } else if (setting >= PC_ROWS) {
            continue;
        } else {
            const uint16_t choice = u16(values + 2u * (unsigned)setting);
            label = text_in(language, MSG_ROWS + (unsigned)setting);
            value = value_for(language, (unsigned)setting, choice);
        }
        if (label != 0u)
            host.draw_text(label, right_x + RIGHT_LABEL, TEXT_Y + (int)row * ROW_H, chosen, 0u);
        if (value != 0u)
            host.draw_text(value, right_x + ROW_W - RIGHT_LABEL, TEXT_Y + (int)row * ROW_H, chosen, 2u);
    }
    drawing_pc = false;
    memset(recomp_memory(port_text, 2u * 2u * PORT_TEXT * PORTS), 0, 2u * 2u * PORT_TEXT * PORTS);

    uint32_t help;
    if (on_categories || setting_at(cursor) >= PC_ROWS) {
        help = text_in(language, MSG_CATEGORY_HELP + category);
    } else {
        const int setting = setting_at(cursor);
        help = text_in(language, setting >= PC_ROWS ? MSG_CATEGORY_HELP + category
            : MSG_HELP + (setting < 0 ? HELP_NEXT
                : live[setting] ? HELP_NOW : after_online[setting] ? HELP_LEAVE : HELP_NEXT));
    }
    if (help != 0u) host.draw_description(help);
}

void recomp_pc_settings_install(const RecompPcSettingsHost *with, const uint8_t choices[RECOMP_PC_SETTING_COUNT])
{
    host = with != NULL ? *with : (RecompPcSettingsHost){0};
    drawing_top = false;
    drawing_pc = false;
    pc_requested = false;
    jukebox_mode = from_menu = false;
    titles_swapped = false; /* each boot loads the game's nodes afresh */
    memcpy(live, ALWAYS_LIVE, sizeof live);
    category = 0u;
    on_categories = true;
    drawing_categories = false;
    values = recomp_runner_alloc(2u * PC_ROWS, 4u);
    volume_text = recomp_runner_alloc(2u * VOLUME_TEXT * 3u, 4u);
    shown = recomp_runner_alloc(2u * SHOWN, 4u);
    layout = recomp_runner_alloc(28u * LAYOUT_RECORDS + 4u, 4u);
    category_layout = recomp_runner_alloc(28u * CATEGORIES + 4u, 4u);
    probe = recomp_runner_alloc(4u, 4u);
    empty_text = recomp_runner_alloc(2u, 2u);
    quick = false;
    port_text = recomp_runner_alloc(2u * 2u * PORT_TEXT * PORTS, 4u);
    for (unsigned row = 0u; row < PC_ROWS; ++row)
        set_u16(values + 2u * row, choices[row] < CHOICES[row] ? choices[row] : 0u);

    /* Page 8's row record (0) and value record (4), 26 apart, then the end. */
    reset_layout();
    reset_category_layout();

    for (unsigned m = 0u; m < MSG_COUNT; ++m) {
        const recomp_utf16 *text[6];
        for (unsigned l = 0u; l < 6u; ++l) text[l] = message_text(language_text(l), m);
        recomp_runner_text_set(RECOMP_RUNNER_TEXT_PC + m, text);
    }

    /* As page 8: start and enter reset the layout, draw shows the page, and
       in and leave draw it sliding. 0x95a70 waits on a null entry forever. */
    /* The Jukebox's buffers and layout, as PC Settings' for its rows. */
    jb_values = recomp_runner_alloc(2u * JB_ROWS, 4u);
    jb_layout = recomp_runner_alloc(28u * 2u * JB_ROWS + 4u, 4u);
    jb_labels = recomp_runner_alloc(2u * JB_TEXT * JB_ROWS, 4u);
    jb_texts = recomp_runner_alloc(2u * JB_TEXT * JB_ROWS, 4u);
    jb_help = recomp_runner_alloc(2u * JB_HELP, 4u);
    for (unsigned record = 0u; record < 2u * JB_ROWS; ++record) {
        const unsigned row = record % JB_ROWS;
        const bool value = record >= JB_ROWS;
        const uint32_t to = jb_layout + 28u * record, at = (0x5du + 26u * row) << 16 | (value ? 0x1e0u : 0x10au);
        memcpy(recomp_memory(to, 28u), recomp_memory(LAYOUT_TEMPLATE + 28u * (value ? 4u : 0u), 28u), 28u);
        set_u32(to, at);
        set_u32(to + 4u, at);
    }
    set_u32(jb_layout + 28u * 2u * JB_ROWS, 0u);
    recomp_runner_text_set_address(RECOMP_RUNNER_TEXT_JUKEBOX_HELP, jb_help);

    set_u32(PAGE_RESET_ENTER + 4u * PC_PAGE, PC_RESET);
    set_u32(PAGE_RESET_LEAVE + 4u * PC_PAGE, PC_RESET);
    set_u32(PAGE_DRAW_ENTER + 4u * PC_PAGE, PC_DRAW);
    set_u32(PAGE_DRAW_LEAVE + 4u * PC_PAGE, PC_DRAW_LEAVE);
    set_u32(PAGE_DRAW_SHOWN + 4u * PC_PAGE, PC_DRAW);
}

/* ---- Input ---------------------------------------------------------- */

/* As the top list's back: out of Options to the main menu. Page 19 stays in
   charge (nothing drawn, no input) while Options fades out; entering Options
   again clears it. */
static void leave_options(void)
{
    call1(sub_00134950, 1u);
    kernel_call_lifted(sub_00020A70, NULL, 0u);
}

static void open_page(void)
{
    from_menu = true;
    set_u16(DEPTH, 1u);
    set_u16(CURSORS + 2u, 0u);
    set_u16(PAGE, PC_PAGE);
}

/* The category list: up and down choose, and its settings show beside it;
   confirm or right goes into them. */
static void category_input(void)
{
    const uint32_t navigate[2] = {CURSORS + 2u, CATEGORIES};
    kernel_call_lifted(sub_0011B8D0, navigate, 2u);
    const uint16_t row = u16(CURSORS + 2u);
    const uint32_t back[2] = {row, CATEGORIES};
    if ((kernel_call_lifted(sub_0011BCA0, back, 2u) & 0xffu) != 0u) {
        set_u16(DEPTH, 0u);
        set_u16(PAGE, 0u);
        if (host.closed != NULL) host.closed(host.context);
        leave_options();
        return;
    }
    if (row >= CATEGORIES) return;
    if (row != category) {
        category = row;
        reset_layout();
    }
    set_u16(probe, 1u);
    const uint32_t step[4] = {probe, 3u, 1u, 0u};
    kernel_call_lifted(sub_0011B9F0, step, 4u);
    if (u16(probe) == 2u || (call1(sub_0011BDA0, 1u) & 0xffu) != 0u) {
        on_categories = false;
        set_u16(CURSORS + 2u, 0u);
    }
}

/* The settings: left and right step the selected one; back returns to the categories. */
static void pc_input(void)
{
    if (on_categories) {
        category_input();
        return;
    }
    const uint32_t count = category_rows(category);
    const uint32_t navigate[2] = {CURSORS + 2u, count};
    kernel_call_lifted(sub_0011B8D0, navigate, 2u);
    const uint16_t row = u16(CURSORS + 2u);
    const uint32_t back[2] = {row, count};
    if ((kernel_call_lifted(sub_0011BCA0, back, 2u) & 0xffu) != 0u) {
        on_categories = true;
        set_u16(CURSORS + 2u, (uint16_t)category);
        return;
    }
    const int setting = setting_at(row);
    if (setting == REBIND_ROW_PC) {
        if ((call1(sub_0011BDA0, 1u) & 0xffu) != 0u) recomp_button_config_open_from_pc();
        return;
    }
    if (setting < 0 || setting >= PC_ROWS) return; /* the controller rows only show */
    sync_volumes();
    const uint32_t value = values + 2u * (unsigned)setting;
    const uint16_t before = u16(value);
    const bool volume = game_volume((unsigned)setting) >= 0; /* stops at 0 and 100, as the game's page does */
    const uint32_t step[4] = {value, volume ? VOLUME_MAX : CHOICES[setting], volume ? 0u : 1u, 0u};
    kernel_call_lifted(sub_0011B9F0, step, 4u);
    const uint16_t after = u16(value);
    if (after != before) change((unsigned)setting, after);
}

/* The Jukebox's rows: up and down, left and right step a row's choice, A acts. */
static void jukebox_input(void)
{
    const uint32_t navigate[2] = {CURSORS + 2u, JB_ROWS};
    kernel_call_lifted(sub_0011B8D0, navigate, 2u);
    const uint16_t row = u16(CURSORS + 2u);
    const uint32_t back[2] = {row, JB_ROWS};
    if ((kernel_call_lifted(sub_0011BCA0, back, 2u) & 0xffu) != 0u) {
        recomp_jukebox_page_closed();
        set_u16(DEPTH, 0u);
        set_u16(PAGE, 0u);
        leave_options();
        return;
    }
    if (row >= JB_ROWS) return;
    refresh_jukebox();
    const uint32_t value = jb_values + 2u * row;
    const uint16_t before = u16(value);
    const uint32_t step[4] = {value, recomp_jukebox_choices(row), 1u, 0u};
    kernel_call_lifted(sub_0011B9F0, step, 4u);
    const uint16_t after = u16(value);
    if (after != before) recomp_jukebox_choose(row, after);
    if ((call1(sub_0011BDA0, 1u) & 0xffu) != 0u) recomp_jukebox_confirm(row);
    refresh_jukebox();
}

/* Options' two SETTINGS titles are static layout nodes of group 7 (0x688130
   lists each group's nodes; 0xb29c0 draws a 0x101 node with 0xb1060: +4 the
   sprite, +0xc/+0xe x and y in 1/16 px, +0x11 the anchor, bits 0-1 1 to
   centre on its own width, +0x14/+0x18 the scales). Node 0x18, a child of
   Options' banner (0x70028, drawn by 0xa3ee0 for frontend mode 0xa), is the
   label at the top left: sprite 0x70009, the main menu's SETTINGS word
   (96x24). Node 9, which only 0x95a70 draws, is the large title: sprite
   0x7001f (179x37, x 0x1a00). While the Jukebox shows, both draw its main
   menu label, cut from the same 24-row words; the large one scaled to 37 rows
   and centred where SETTINGS was. The nodes are put back when it closes. */
enum {
    LAYOUT_GROUPS = 0x00688130u,
    TITLE_GROUP = 7u,
    SMALL_TITLE = 0x18u,
    LARGE_TITLE = 9u,
    NODE_SIZE = 0x20u,
    SETTINGS_WORD = 0x70009u,
    SETTINGS_TITLE = 0x7001fu,
    LARGE_TITLE_W = 179,
    LARGE_TITLE_H = 37,
    WORD_ROWS = 24,
};
static uint8_t title_nodes[2][NODE_SIZE]; /* the game's own, while swapped */

static uint32_t title_node(uint32_t index)
{
    const uint32_t nodes = *recomp_memory_u32(LAYOUT_GROUPS + 4u * TITLE_GROUP);
    return nodes != 0u ? *recomp_memory_u32(nodes + 4u * index) : 0u;
}

static void jukebox_titles(bool on)
{
    if (on == titles_swapped) return;
    const uint32_t label = recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL);
    const uint32_t nodes[2] = {title_node(SMALL_TITLE), title_node(LARGE_TITLE)};
    if (!on) {
        for (unsigned i = 0u; i < 2u; ++i)
            if (nodes[i] != 0u && *recomp_memory_u32(nodes[i] + 4u) == label)
                memcpy(recomp_memory(nodes[i], NODE_SIZE), title_nodes[i], NODE_SIZE);
        titles_swapped = false;
        return;
    }
    if (recomp_runner_sprite_texels(RECOMP_RUNNER_SPRITE_JUKEBOX_LABEL) == 0u ||
        nodes[0] == 0u || nodes[1] == 0u ||
        *recomp_memory_u32(nodes[0] + 4u) != SETTINGS_WORD ||
        *recomp_memory_u32(nodes[1] + 4u) != SETTINGS_TITLE)
        return;
    for (unsigned i = 0u; i < 2u; ++i) memcpy(title_nodes[i], recomp_memory(nodes[i], NODE_SIZE), NODE_SIZE);
    const float scale = (float)LARGE_TITLE_H / (float)WORD_ROWS;
    set_u32(nodes[0] + 4u, label);
    set_u32(nodes[1] + 4u, label);
    set_u16(nodes[1] + 0xcu, (uint16_t)(u16(nodes[1] + 0xcu) + LARGE_TITLE_W * 16 / 2));
    uint8_t *anchor = recomp_memory(nodes[1] + 0x11u, 1u);
    *anchor = (uint8_t)((*anchor & ~3u) | 1u);
    memcpy(recomp_memory(nodes[1] + 0x14u, 4u), &scale, 4u);
    memcpy(recomp_memory(nodes[1] + 0x18u, 4u), &scale, 4u);
    titles_swapped = true;
}

static void options_update(void)
{
    if (recomp_jukebox_take_request()) {
        /* The main menu's JUKEBOX: straight into its page. */
        jukebox_mode = true;
        jukebox_titles(true);
        recomp_jukebox_page_opened();
        reset_jb_layout();
        refresh_jukebox();
        open_page();
    } else if (pc_requested) {
        /* The main menu's PC SETTINGS: straight into its category list. */
        pc_requested = jukebox_mode = false;
        category = 0u;
        on_categories = true;
        reset_layout();
        reset_category_layout();
        open_page();
    }
    if (from_menu && u16(DEPTH) == 0u) {
        /* Leaving for the main menu: the Options list never shows. */
        kernel_return_caller_cleanup(1u);
        return;
    }
    if (u16(DEPTH) != 0u && u16(PAGE) == PC_PAGE) {
        if (jukebox_mode) jukebox_input();
        else pc_input();
        kernel_return_caller_cleanup(1u);
    } else if (recomp_button_config_input()) {
        kernel_return_caller_cleanup(1u);
    } else {
        sub_0011CFC0();
    }
}

static void row_count(void (*original)(void))
{
    const uint16_t page = (uint16_t)kernel_arg(1u);
    uint32_t rows;
    if (page == PC_PAGE) kernel_return_caller_cleanup(page_rows());
    else if (recomp_button_config_rows(page, &rows)) kernel_return_caller_cleanup(rows);
    else original();
}
static void row_count_main(void) { row_count(sub_0011AC90); }
static void row_count_alias(void) { row_count(sub_0011AD10); }

/* Options starts: whatever page 19 left behind is over. */
static void options_init(void)
{
    if (jukebox_mode) recomp_jukebox_page_closed(); /* releases its mute */
    jukebox_mode = from_menu = quick = false;
    jukebox_titles(false);
    sub_0011AFD0();
}

static void options_draw(void)
{
    if (from_menu && u16(DEPTH) == 0u) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    drawing_top = true;
    sub_00095A70();
    drawing_top = false;
}

/* 0x97830 (sprite, x, y, layer, fade, colour, scale, mode, flags) */
static void sprite(void)
{
    /* Page 19 stands alone: no top list beside it. */
    if (drawing_top && from_menu && (kernel_arg(2u) == 0xf0u || kernel_arg(2u) == 0xf6u)) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    sub_00097830();
}

/* 0x978e0: the category list's labels draw left of the settings'. Button
   Config's hook (button_config.c) still sees every text. */
static void text_draw(void)
{
    if (drawing_categories && kernel_arg(2u) == LABEL_X) set_arg(2u, LABEL_X - 0x10au + CATEGORY_X);
    const RecompFunction next = recomp_button_config_lookup_manual(TEXT_DRAW);
    if (next != NULL) next();
    else sub_000978E0();
}

/* 0x91560 (page, cursor, fade): the help line. */
static void help(void)
{
    const uint16_t page = (uint16_t)kernel_arg(1u), row = (uint16_t)kernel_arg(2u);
    uint32_t args[3] = {kernel_arg(1u), kernel_arg(2u), kernel_arg(3u)};
    unsigned message = 0u; /* the game's own */
    if (page == PC_PAGE && jukebox_mode) {
        args[0] = 0u;
        args[1] = 0u;
        put_text(jb_help, JB_HELP, recomp_jukebox_help(row));
        recomp_runner_text_redirect(0xc4u, RECOMP_RUNNER_TEXT_JUKEBOX_HELP);
        const uint32_t eax = kernel_call_lifted(sub_00091560, args, 3u);
        recomp_runner_text_redirect(0u, 0u);
        kernel_return_caller_cleanup(eax);
        return;
    } else if (page == PC_PAGE) {
        args[0] = 0u;
        args[1] = 0u;
        const int setting = setting_at(row);
        if (!on_categories && setting == REBIND_ROW_PC) {
            message = RECOMP_RUNNER_TEXT_BUTTON_CONFIG + 1u;
        } else {
            message = RECOMP_RUNNER_TEXT_PC + (on_categories || setting >= PC_ROWS ? MSG_CATEGORY_HELP + category : MSG_HELP +
                (setting < 0 ? HELP_NEXT : live[setting] ? HELP_NOW : after_online[setting] ? HELP_LEAVE : HELP_NEXT));
        }
    } else {
        message = recomp_button_config_help(page, row, args);
    }
    /* The help line draws message 0xc4 for the row passed. */
    if (message != 0u) recomp_runner_text_redirect(0xc4u, message);
    const uint32_t eax = kernel_call_lifted(sub_00091560, args, 3u);
    recomp_runner_text_redirect(0u, 0u);
    kernel_return_caller_cleanup(eax);
}

/* ---- Page 19 ----------------------------------------------------------- */

static void page_layout(void)
{
    const uint16_t page = (uint16_t)kernel_arg(1u);
    const uint32_t own = recomp_button_config_layout(page);
    if (page == PC_PAGE) kernel_return_caller_cleanup(jukebox_mode ? jb_layout : drawing_categories ? category_layout : layout);
    else if (own != 0u) kernel_return_caller_cleanup(own);
    else sub_00090AD0();
}

/* 0x90f00 (context, layout, value mask, cursor, rows, leaving). */
static void page_cursor(void)
{
    const uint32_t own = recomp_button_config_cursor(kernel_arg(2u));
    if (own != 0u) set_arg(2u, own);
    sub_00090F00();
}

/* 0x910a0 (page, row) for labels; for values 0x93270 asks 0x91370 (page,
   value row) for a kind and then 0x910a0 (kind, choice) for the text. */
static void page_text(void)
{
    if (recomp_button_config_text()) return;
    if (drawing_pc && jukebox_mode) {
        const uint16_t key = (uint16_t)kernel_arg(1u);
        if (key == PC_PAGE && kernel_arg(2u) < JB_ROWS) {
            const unsigned row = kernel_arg(2u);
            kernel_return_caller_cleanup(put_text(jb_labels + 2u * JB_TEXT * row, JB_TEXT, recomp_jukebox_label(row)));
            return;
        }
        if (key >= VALUE_KIND && key < VALUE_KIND + JB_ROWS) {
            const unsigned row = key - VALUE_KIND;
            kernel_return_caller_cleanup(put_text(jb_texts + 2u * JB_TEXT * row, JB_TEXT, recomp_jukebox_value(row)));
            return;
        }
    }
    if (drawing_pc) {
        const uint16_t key = (uint16_t)kernel_arg(1u);
        if (key == PC_PAGE && drawing_categories && kernel_arg(2u) < CATEGORIES) {
            kernel_return_caller_cleanup(text_for(MSG_CATEGORIES + kernel_arg(2u)));
            return;
        }
        const int setting = setting_at(key == PC_PAGE ? kernel_arg(2u) : key - VALUE_KIND);
        if (setting == REBIND_ROW_PC && (key == PC_PAGE || (key >= VALUE_KIND && key < VALUE_KIND + SHOWN))) {
            uint32_t text = empty_text;
            if (key == PC_PAGE)
                recomp_runner_text_lookup(RECOMP_RUNNER_TEXT_BUTTON_CONFIG, game_language(), &text);
            kernel_return_caller_cleanup(text);
            return;
        }
        if (setting >= PORT_ROW && setting < PORT_ROW + PORTS && (key == PC_PAGE || (key >= VALUE_KIND && key < VALUE_KIND + SHOWN))) {
            const unsigned port = (unsigned)setting - PORT_ROW;
            kernel_return_caller_cleanup(key == PC_PAGE ? port_label(port) : port_value(port));
            return;
        }
        if (key == PC_PAGE && setting >= 0) {
            kernel_return_caller_cleanup(text_for(MSG_ROWS + (unsigned)setting));
            return;
        }
        if (key >= VALUE_KIND && key < VALUE_KIND + SHOWN && setting >= 0) {
            const uint32_t choice = kernel_arg(2u) & 0xffffu;
            kernel_return_caller_cleanup(value_for(game_language(), (unsigned)setting, choice));
            return;
        }
    }
    sub_000910A0();
}

/* Every shown row has a value, so the value row is the row. */
static void value_text(void)
{
    if ((uint16_t)kernel_arg(1u) == PC_PAGE && kernel_arg(2u) < page_rows())
        kernel_return_caller_cleanup(VALUE_KIND + kernel_arg(2u));
    else sub_00091370();
}

static void pc_reset(void)
{
    if (jukebox_mode) {
        reset_jb_layout();
    } else {
        reset_layout();
        reset_category_layout();
    }
    kernel_return_caller_cleanup(0u);
}

/* As page 8's 0x93df0 and 0x93e90: rows, values, then the cursor. PC
   Settings draws its category list first the same way, without values; the
   list the cursor is not in shows no cursor. */
static void pc_page_draw(uint32_t leaving)
{
    const uint32_t context = kernel_arg(1u), fade = *recomp_memory_u32(context + 0x10u);
    const uint32_t cursor = u16(CURSORS + 2u);
    static unsigned reported;
    if (reported < 2u) {
        fprintf(stderr, "recomp pc settings: page draws, leaving %u, cursor %u\n", leaving, cursor);
        ++reported;
    }
    drawing_pc = true;
    if (!jukebox_mode) {
        drawing_categories = true;
        const uint32_t labels[4] = {PC_PAGE, category, fade, leaving};
        kernel_call_lifted(sub_00091440, labels, 4u);
        const uint32_t mark[6] = {context, category_layout, 0u, on_categories ? category : NO_CURSOR, CATEGORIES, leaving};
        kernel_call_lifted(sub_00090F00, mark, 6u);
        drawing_categories = false;
        refresh_shown();
    } else {
        refresh_jukebox();
    }
    const unsigned rows_shown = page_rows();
    const uint32_t row_cursor = jukebox_mode || !on_categories ? cursor : NO_CURSOR, mask = (1u << rows_shown) - 1u;
    const uint32_t rows[4] = {PC_PAGE, row_cursor, fade, leaving};
    kernel_call_lifted(sub_00091440, rows, 4u);
    const int cursor_setting = !jukebox_mode && !on_categories ? setting_at(cursor) : -1;
    const uint32_t value_cursor = !jukebox_mode && category == CONTROLLERS &&
        (cursor_setting < 0 || cursor_setting >= PC_ROWS) ? NO_CURSOR : row_cursor;
    const uint32_t value_args[6] = {PC_PAGE, value_cursor, fade, mask, jukebox_mode ? jb_values : shown, leaving};
    kernel_call_lifted(sub_00093270, value_args, 6u);
    /* (context, layout, value mask, cursor, rows, leaving): 0 enters/shows
       the bars and cursor, 1 fades/slides them out while leaving. */
    const uint32_t mark[6] = {context, jukebox_mode ? jb_layout : layout, mask, row_cursor, rows_shown, leaving};
    const uint32_t eax = kernel_call_lifted(sub_00090F00, mark, 6u);
    drawing_pc = false;
    memset(recomp_memory(port_text, 2u * 2u * PORT_TEXT * PORTS), 0, 2u * 2u * PORT_TEXT * PORTS);
    kernel_return_caller_cleanup(eax);
}
static void pc_draw(void) { pc_page_draw(0u); }
static void pc_draw_leave(void) { pc_page_draw(1u); }

RecompFunction recomp_pc_settings_lookup_manual(uint32_t guest_address)
{
    switch (guest_address) {
    case OPTIONS_INIT: return options_init;
    case OPTIONS_UPDATE: return options_update;
    case ROW_COUNT: return row_count_main;
    case ROW_COUNT_ALIAS: return row_count_alias;
    case OPTIONS_DRAW: return options_draw;
    case SPRITE: return sprite;
    case TEXT_DRAW: return text_draw;
    case HELP: return help;
    case PAGE_LAYOUT: return page_layout;
    case PAGE_TEXT: return page_text;
    case VALUE_TEXT: return value_text;
    case PAGE_CURSOR: return page_cursor;
    case PC_RESET: return pc_reset;
    case PC_DRAW: return pc_draw;
    case PC_DRAW_LEAVE: return pc_draw_leave;
    default: return recomp_button_config_lookup_manual(guest_address);
    }
}

