#include "herdr_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <lvgl.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "assets/logo_claude.h"
#include "assets/logo_codex.h"
#include "activity_log.h"
#include "avatar.h"
#include "i18n.h"
#include "led_status.h"
#include "herdr_model.h"
#include "money.h"
#include "herdr_conn.h"
#include "herdr_kb.h"
#include "herdr_ui_settings.h"
#include "lockscreen.h"
#include "panel_cfg.h"
#include "term_view.h"
#include "ui_theme.h"
#include "dev_shot.h"

#define DETAIL_POLL_TICKS 20   /* 20 x 150ms = 3s entre read_pane */
#define SCROLL_POLL_TICKS 2    /* rolando, a tela nova vem em 300ms */
#define HEAT_COLS         16
#define HEAT_CELLS        (HEAT_COLS * 2)   /* mapa de calor: duas fileiras */
#define STATUS_BUCKETS    4    /* bloqueada, concluída, trabalhando, ociosa */
#define ACTION_BAR_H      48
#define SESS_CHIP_H       44   /* filtros por status, abaixo da topbar */
#define SESS_LIST_Y       (UI_TOPBAR_H + SESS_CHIP_H + 6)
#define SESS_TILE_GAP     4    /* respiro entre os blocos do mosaico */
#define SESS_TILE_H       44   /* alvo de toque mínimo */
/* Medidas da home: as duas primeiras entram no cálculo do slot do avatar
   (avatar_slot_h(), em avatar.h), então mexer aqui pede conferir lá. */
#define HOME_PAD_TOP      20
#define HOME_HERO_H       62   /* faixa do relógio, do sino e do cadeado */
#define HOME_PAD_X        12
#define HOME_GAP          12   /* respiro entre os blocos da home */
#define HOST_CARD_H       112  /* expandido: barra + grade + legenda */
#define HOST_CARD_MIN_H   50   /* recolhido: nome, total e barra */
/* Largura útil do card (padding de 12 de cada lado); a barra é dividida nela
   em pixels porque o flex_grow arredonda para baixo e deixava sobra à direita. */
#define HOST_BAR_W        (s_host_area_w - 24)
#define HOST_CARD_GAP     6

/* --- telas --- */
static lv_obj_t *s_home;
static lv_obj_t *s_sessions;
static lv_obj_t *s_dash;
static lv_obj_t *s_detail;
static lv_obj_t *s_kb_overlay;

/* --- home --- */
static lv_obj_t *s_clock;
static lv_obj_t *s_date;
static lv_obj_t *s_beacon;      /* sino: alguma sessão espera decisão */
static lv_obj_t *s_beacon_lbl;
static lv_obj_t *s_lock_icon;   /* cadeado: terminal exige o padrão */
static bool s_lock_shown;
static lv_obj_t *s_host_area;

/* Um card por host pareado e mais um por máquina que o Herdr dele espelha
   (machine != ""). Cabe um remoto por host além do próprio; o excedente fica
   só na aba de sessões. */
#define HOST_CARDS_MAX (CFG_MAX_HOSTS * 2)
typedef struct {
    int       host;
    char      machine[16];
    lv_obj_t *status;
    lv_obj_t *card;
    lv_obj_t *details;                  /* grade + legenda, só expandido */
    bool      expanded;
    lv_obj_t *segs[STATUS_BUCKETS];     /* barra proporcional por status */
    lv_obj_t *legend[STATUS_BUCKETS];   /* "● n" de cada status */
    lv_obj_t *cells[HEAT_CELLS];
} host_widget_t;
static host_widget_t s_hw[HOST_CARDS_MAX];
static int s_hw_count;
static lv_coord_t s_host_area_w;

/* --- sessões --- */
static lv_obj_t *s_sess_list;
static lv_obj_t *s_lbl_group;   /* ícone do botão de agrupamento */
static lv_obj_t *s_lbl_sort;    /* ícone do botão de ordenação */
static lv_obj_t *s_lbl_view;    /* ícone do botão lista/mosaico */
static bool s_group_by_host = true;
static bool s_sort_priority;
static bool s_view_grid;
/* Filtro por status (bit = status_bucket). Abre só no que pede ação. */
static uint8_t s_filter = (1u << 0) | (1u << 1);
static lv_obj_t *s_chip[STATUS_BUCKETS];
static lv_obj_t *s_chip_lbl[STATUS_BUCKETS];

/* Cronômetros das sessões em "working". O since fica junto do ponteiro em vez
   de um índice para s_ui_agents: aquele array é recopiado a cada geração nova,
   mas a lista só se reconstrói com a aba aberta, então um índice guardado
   passaria a apontar para outro agente. */
typedef struct {
    lv_obj_t *label;
    uint32_t  since;
} sess_timer_t;
static sess_timer_t s_sess_timers[HERDR_MAX_AGENTS_TOTAL];
static int          s_sess_timer_count;
static time_t       s_last_timer_sec;

/* --- dash: duas páginas num tileview, trocadas arrastando na horizontal --- */
typedef enum {
    DASH_PAGE_USAGE = 0,
    DASH_PAGE_ACTIVITY,
    DASH_PAGE_COUNT,
} dash_page_t;

static lv_obj_t *s_dash_tv;
static lv_obj_t *s_dash_title;
static lv_obj_t *s_dash_dot[DASH_PAGE_COUNT];
static lv_obj_t *s_dash_list;       /* tile (0,0): cards de uso */
static lv_obj_t *s_activity_list;   /* tile (1,0): feed de eventos */
static dash_page_t s_dash_page;       /* página para onde o snap aponta */
static dash_page_t s_dash_title_page; /* qual título está escrito agora */
/* Reconstruir a página escondida a cada mudança do modelo seria CPU jogada
   fora; marcar aqui e resolver quando ela entra em cena preserva de brinde a
   rolagem vertical, que o lv_obj_clean zera. */
static bool s_page_dirty[DASH_PAGE_COUNT];
static herdr_limits_t s_ui_limits[HERDR_MAX_PROVIDERS * CFG_MAX_HOSTS];
static int s_ui_limit_count;

/* --- detalhe --- */
static lv_obj_t *s_detail_title;
static lv_obj_t *s_detail_dot;
static lv_obj_t *s_term_cont;
static lv_obj_t *s_term_view;

/* --- teclado --- */
static lv_obj_t *s_kb_ta;
static lv_obj_t *s_keyboard;

/* --- estado --- */
static const char *TAG = "herdr_ui";
static ui_tab_t s_tab = UI_TAB_HOME;
static herdr_agent_t s_ui_agents[HERDR_MAX_AGENTS_TOTAL];
static int s_ui_agent_count;
static char s_detail_pane[HERDR_ID_LEN];
static int s_detail_host = -1;
static bool s_detail_open;
/* alvo do teclado; guardado à parte porque o detalhe pode fechar antes do envio */
static char s_kb_pane[HERDR_ID_LEN];
static int s_kb_host = -1;
static uint32_t s_last_generation = UINT32_MAX;
static int s_poll_tick;
static int s_heap_tick;
static int s_last_minute = -1;

static const char *host_label(int host)
{
    if (host < 0 || host >= CFG_MAX_HOSTS) {
        return "?";
    }
    const panel_host_t *h = &panel_cfg_get()->hosts[host];
    return h->name[0] ? h->name : (h->host[0] ? h->host : "auto");
}

/** De onde o agente é: a máquina remota, ou o host que o trouxe. */
static const char *agent_origin(const herdr_agent_t *a)
{
    return a->machine[0] ? a->machine : host_label(a->host);
}

/* O project sem o código da máquina ("WAL/bnmp" -> "bnmp"): onde a origem já
   aparece por extenso, o código só repete. */
static const char *agent_project(const herdr_agent_t *a)
{
    const char *slash = a->machine[0] ? strchr(a->project, '/') : NULL;
    return slash ? slash + 1 : a->project;
}

/** Ordem de urgência para o modo prioridade: bloqueado primeiro. */
/* Ordem de quem pede atenção primeiro: "done" (terminou, ninguém abriu ainda)
   vem antes de "working", que não espera nada de quem olha o painel. */
static int status_rank(const char *status)
{
    if (strcmp(status, "blocked") == 0) return 0;
    if (strcmp(status, "done") == 0)    return 1;
    if (strcmp(status, "working") == 0) return 2;
    if (strcmp(status, "idle") == 0)    return 3;
    return 4;
}

/** Status agrupado nos 4 baldes do filtro e da home; desconhecido conta como ocioso. */
static int status_bucket(const char *status)
{
    int r = status_rank(status);
    return r < STATUS_BUCKETS ? r : STATUS_BUCKETS - 1;
}

/* Nome canônico de cada balde, para ui_status_color. */
static const char *const BUCKET_STATUS[STATUS_BUCKETS] = {"blocked", "done", "working", "idle"};

/* ---------- navegação ---------- */

static void rebuild_session_rows(void);
static void rebuild_dash_cards(void);
static void rebuild_activity(void);
static void dash_rebuild_page(dash_page_t page);
static bool fmt_when(char *buf, size_t size, time_t now, uint32_t t);

static void show_tab(ui_tab_t tab)
{
    s_tab = tab;
    lv_obj_add_flag(s_home, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_sessions, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_dash, LV_OBJ_FLAG_HIDDEN);
    herdr_ui_settings_hide();
    switch (tab) {
    case UI_TAB_SESSIONS:
        /* a lista só se reconstrói com a aba aberta, então o que chegou
           enquanto ela estava escondida precisa ser montado agora */
        rebuild_session_rows();
        lv_obj_clear_flag(s_sessions, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_sessions);
        break;
    case UI_TAB_DASH:
        /* As duas páginas, e não só a visível: a vizinha entra no quadro assim
           que o dedo começa a arrastar, então não pode estar vazia. Sai de
           graça porque a tela ainda está HIDDEN e a LVGL corta a invalidação
           no pai escondido — só o clear_flag abaixo custa um quadro. */
        s_page_dirty[DASH_PAGE_USAGE]    = true;
        s_page_dirty[DASH_PAGE_ACTIVITY] = true;
        dash_rebuild_page(DASH_PAGE_USAGE);
        dash_rebuild_page(DASH_PAGE_ACTIVITY);
        lv_obj_clear_flag(s_dash, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_dash);
        break;
    case UI_TAB_SETTINGS:
        herdr_ui_settings_show();
        break;
    default:
        lv_obj_clear_flag(s_home, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_home);
        break;
    }
}

static void dock_cb(lv_event_t *e)
{
    show_tab((ui_tab_t)(intptr_t)lv_event_get_user_data(e));
}

void herdr_ui_show_settings(void)
{
    show_tab(UI_TAB_SETTINGS);
}

static void do_open_detail(const herdr_agent_t *agent)
{
    strlcpy(s_detail_pane, agent->pane_id, HERDR_ID_LEN);
    s_detail_host = agent->host;
    s_detail_open = true;
    s_poll_tick = DETAIL_POLL_TICKS;  /* força read_pane no próximo tick */
    lv_label_set_text_fmt(s_detail_title, "%s / %s \xC2\xB7 %s",
                          agent_origin(agent), agent_project(agent), agent->agent);
    lv_obj_set_style_bg_color(s_detail_dot, ui_status_color(agent->status), 0);
    term_view_clear(s_term_view, T(STR_LOADING));
    lv_obj_clear_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_detail);
}

/* Sessão que espera o desbloqueio. Guardada por valor porque s_ui_agents é
   recopiado a cada geração do modelo enquanto o padrão está sendo desenhado. */
static herdr_agent_t s_pending_agent;
static bool s_pending_valid;

static void unlock_then_open_cb(void)
{
    if (!s_pending_valid) {
        return;
    }
    s_pending_valid = false;
    for (int i = 0; i < s_ui_agent_count; i++) {
        if (s_ui_agents[i].host == s_pending_agent.host &&
            strcmp(s_ui_agents[i].pane_id, s_pending_agent.pane_id) == 0) {
            do_open_detail(&s_ui_agents[i]);   /* título e status frescos */
            return;
        }
    }
    /* a sessão morreu durante o desbloqueio: destrava e fica onde está */
}

/* Único caminho para o terminal, e por isso o ponto onde o bloqueio de tela
   entra: bloqueado, pede o padrão e abre a sessão tocada no acerto. */
static void open_detail(const herdr_agent_t *agent)
{
    if (lockscreen_is_locked()) {
        s_pending_agent = *agent;
        s_pending_valid = true;
        lockscreen_request_unlock(unlock_then_open_cb);
        return;
    }
    do_open_detail(agent);
}

static void close_detail(void)
{
    herdr_conn_release_pane(s_detail_host, s_detail_pane);  /* devolve a resolução */
    s_detail_open = false;
    s_detail_pane[0] = '\0';
    s_detail_host = -1;
    lv_obj_add_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- callbacks ---------- */

static void row_clicked_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < s_ui_agent_count) {
        open_detail(&s_ui_agents[idx]);
    }
}

static void back_clicked_cb(lv_event_t *e)
{
    (void)e;
    close_detail();
}

/* Sino da home: abre a primeira sessão que está esperando decisão. Resolvida
   ela, o status muda e o beacon passa a apontar para a seguinte. */
static void beacon_clicked_cb(lv_event_t *e)
{
    (void)e;
    for (int i = 0; i < s_ui_agent_count; i++) {
        if (strcmp(s_ui_agents[i].status, "blocked") == 0) {
            open_detail(&s_ui_agents[i]);
            return;
        }
    }
}

/* Cadeado da home: desbloquear por aqui só arma o prazo de tolerância; sem
   prazo configurado, o padrão volta a ser pedido na próxima sessão aberta. */
static void lock_icon_cb(lv_event_t *e)
{
    (void)e;
    lockscreen_request_unlock(NULL);
}

/* Arraste vertical no terminal: rola a sessão no host (o app decide o que
   fazer com a roda) e antecipa a próxima leitura para o gesto ter resposta. */
static void term_scrolled_cb(int lines, int col, int row)
{
    if (!s_detail_open) {
        return;
    }
    herdr_conn_scroll_pane(s_detail_host, s_detail_pane,
                           lines > 0 ? lines : -lines, lines > 0, col, row);
    if (s_poll_tick < DETAIL_POLL_TICKS - SCROLL_POLL_TICKS) {
        s_poll_tick = DETAIL_POLL_TICKS - SCROLL_POLL_TICKS;
    }
}

static void action_key_cb(lv_event_t *e)
{
    const char *key = lv_event_get_user_data(e);
    if (s_detail_pane[0]) {
        herdr_conn_send_keys(s_detail_host, s_detail_pane, &key, 1);
    }
}

static void action_focus_cb(lv_event_t *e)
{
    (void)e;
    if (s_detail_pane[0]) {
        herdr_conn_focus(s_detail_host, s_detail_pane);
    }
}

static void open_keyboard(int host, const char *pane_id)
{
    s_kb_host = host;
    strlcpy(s_kb_pane, pane_id, HERDR_ID_LEN);
    lv_textarea_set_text(s_kb_ta, "");
    /* sempre reabre na página de letras, como o teclado de celular */
    lv_keyboard_set_mode(s_keyboard, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_obj_clear_flag(s_kb_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_kb_overlay);
}

static void action_prompt_cb(lv_event_t *e)
{
    (void)e;
    if (s_detail_pane[0]) {
        open_keyboard(s_detail_host, s_detail_pane);
    }
}

static void kb_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {          /* checkmark: envia */
        const char *text = lv_textarea_get_text(s_kb_ta);
        if (s_kb_pane[0] && text[0]) {
            herdr_conn_send_text(s_kb_host, s_kb_pane, text);
            static const char *enter = "Enter";
            herdr_conn_send_keys(s_kb_host, s_kb_pane, &enter, 1);
        }
        lv_obj_add_flag(s_kb_overlay, LV_OBJ_FLAG_HIDDEN);
    } else if (code == LV_EVENT_CANCEL) {  /* teclado fechado: cancela */
        lv_obj_add_flag(s_kb_overlay, LV_OBJ_FLAG_HIDDEN);
    }
}

/** O ícone de cada botão mostra o modo em vigor, não o que o toque faria. */
static void update_toolbar_icons(void)
{
    lv_label_set_text(s_lbl_group, s_group_by_host ? UI_ICON_GROUPED : UI_ICON_FLAT);
    lv_label_set_text(s_lbl_sort, s_sort_priority ? UI_ICON_SORT_PRI : UI_ICON_SORT_NAT);
    lv_label_set_text(s_lbl_view, s_view_grid ? UI_ICON_GRID : LV_SYMBOL_LIST);
}

static void toggle_view_cb(lv_event_t *e)
{
    (void)e;
    s_view_grid = !s_view_grid;
    update_toolbar_icons();
    rebuild_session_rows();
}

static void chip_clicked_cb(lv_event_t *e)
{
    s_filter ^= (uint8_t)(1u << (int)(intptr_t)lv_event_get_user_data(e));
    rebuild_session_rows();
}

static void toggle_group_cb(lv_event_t *e)
{
    (void)e;
    s_group_by_host = !s_group_by_host;
    update_toolbar_icons();
    rebuild_session_rows();
}

static void toggle_sort_cb(lv_event_t *e)
{
    (void)e;
    s_sort_priority = !s_sort_priority;
    update_toolbar_icons();
    rebuild_session_rows();
}

/* ---------- home ---------- */

#define BEACON_SWING_PX 4

/**
 * Balanço do sino.
 *
 * A fase percorre dois períodos de seno por rajada, então o repouso cai
 * exatamente em zero — com uma rampa simples de -4 a 4, a pausa entre as
 * rajadas deixaria o ícone parado torto.
 */
static void beacon_swing_cb(void *obj, int32_t phase)
{
    lv_obj_set_style_translate_x(
        obj, lv_trigo_sin((int16_t)phase) * BEACON_SWING_PX / LV_TRIGO_SIN_MAX, 0);
}

/** Mostra o sino enquanto houver sessão esperando decisão; `n` vai no rótulo. */
static void update_beacon(int n)
{
    if (n == 0) {
        lv_anim_del(s_beacon, beacon_swing_cb);
        lv_obj_set_style_translate_x(s_beacon, 0, 0);
        lv_obj_add_flag(s_beacon, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (n > 1) {
        lv_label_set_text_fmt(s_beacon_lbl, LV_SYMBOL_BELL " %d", n);
    } else {
        lv_label_set_text(s_beacon_lbl, LV_SYMBOL_BELL);
    }
    if (!lv_obj_has_flag(s_beacon, LV_OBJ_FLAG_HIDDEN)) {
        return;   /* já tocando: só o rótulo podia ter mudado */
    }
    lv_obj_clear_flag(s_beacon, LV_OBJ_FLAG_HIDDEN);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_beacon);
    lv_anim_set_exec_cb(&a, beacon_swing_cb);
    lv_anim_set_values(&a, 0, 720);
    lv_anim_set_time(&a, 700);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_repeat_delay(&a, 800);   /* toca, pausa, toca */
    lv_anim_start(&a);
}

/**
 * Cadeado da home: aparece enquanto o terminal exigir o padrão e some quando o
 * prazo de tolerância está valendo. Com ele visível o sino anda para o lado.
 */
static void refresh_lock_icon(void)
{
    bool locked = lockscreen_is_locked();
    if (locked == s_lock_shown) {
        return;
    }
    s_lock_shown = locked;
    if (locked) {
        lv_obj_clear_flag(s_lock_icon, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_lock_icon, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_align(s_beacon, LV_ALIGN_RIGHT_MID, locked ? -(UI_ICON_BTN + 10) : 0, -8);
}

/**
 * Lista os cards que a home deve ter, na ordem: cada host habilitado e, logo
 * abaixo dele, as máquinas remotas que trouxe, na ordem em que aparecem.
 */
static int list_host_cards(host_widget_t *out)
{
    const panel_cfg_t *cfg = panel_cfg_get();
    int n = 0;
    for (int h = 0; h < CFG_MAX_HOSTS && n < HOST_CARDS_MAX; h++) {
        if (!cfg->hosts[h].enabled) {
            continue;
        }
        out[n].host = h;
        out[n++].machine[0] = '\0';
        for (int i = 0; i < s_ui_agent_count && n < HOST_CARDS_MAX; i++) {
            const herdr_agent_t *a = &s_ui_agents[i];
            if (a->host != h || !a->machine[0]) {
                continue;
            }
            bool seen = false;
            for (int j = 0; j < n && !seen; j++) {
                seen = out[j].host == h && strcmp(out[j].machine, a->machine) == 0;
            }
            if (!seen) {
                out[n].host = h;
                strlcpy(out[n++].machine, a->machine, sizeof(out[0].machine));
            }
        }
    }
    return n;
}

/**
 * (Re)monta os cards (nome, status e mapa de calor) dentro de s_host_area.
 *
 * A largura entra resolvida em pixels — e não como LV_PCT(100) — porque o passo
 * das células do mapa de calor sai dela, e o layout ainda não foi calculado
 * quando os cards nascem.
 */
/** Toque no card: alterna entre só a barra e barra + grade + legenda. */
static void host_card_toggle(host_widget_t *hw)
{
    hw->expanded = !hw->expanded;
    lv_obj_set_height(hw->card, hw->expanded ? HOST_CARD_H : HOST_CARD_MIN_H);
    if (hw->expanded) {
        lv_obj_clear_flag(hw->details, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(hw->details, LV_OBJ_FLAG_HIDDEN);
    }
}

static void host_card_clicked_cb(lv_event_t *e)
{
    host_card_toggle(&s_hw[(int)(intptr_t)lv_event_get_user_data(e)]);
}

/** Objeto de layout que não rouba o toque do card. */
static lv_obj_t *plain_passive(lv_obj_t *parent)
{
    lv_obj_t *o = ui_plain(parent);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static void fill_host_cards(void)
{
    host_widget_t keys[HOST_CARDS_MAX];
    int count = list_host_cards(keys);
    /* o expandido sobrevive à remontagem (máquina remota que entra ou sai) */
    for (int k = 0; k < count; k++) {
        keys[k].expanded = false;
        for (int w = 0; w < s_hw_count; w++) {
            if (s_hw[w].host == keys[k].host && strcmp(s_hw[w].machine, keys[k].machine) == 0) {
                keys[k].expanded = s_hw[w].expanded;
            }
        }
    }
    lv_obj_clean(s_host_area);
    s_hw_count = 0;

    /* Clampado no passo de projeto: em retrato sobra espaço e o tamanho de hoje
       é o desejado; em paisagem a coluna é estreita e as células encolhem. */
    lv_coord_t step = LV_MIN(17, (s_host_area_w - 24) / HEAT_COLS);
    lv_coord_t cell = step - 4;
    /* Só em paisagem, onde a coluna é alta e os cards colados no topo destoariam
       do mascote ao lado; centrados, os dois blocos ficam na mesma linha. Em
       retrato a faixa é justa e a pilha segue do topo, como sempre foi. E com a
       coluna cheia volta ao topo nas duas: centrar o que não cabe empurraria o
       primeiro card para fora e a rolagem começaria no meio da lista. Conta
       com os cards recolhidos, o estado de partida. */
    bool center = ui_landscape() &&
                  count * HOST_CARD_MIN_H + (count - 1) * HOST_CARD_GAP <= avatar_slot_h();
    lv_obj_set_flex_align(s_host_area, center ? LV_FLEX_ALIGN_CENTER : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    for (int k = 0; k < count; k++) {
        host_widget_t *hw = &s_hw[s_hw_count];
        *hw = keys[k];

        lv_obj_t *card = ui_card(s_host_area, 8);
        hw->card = card;
        lv_obj_set_size(card, LV_PCT(100), hw->expanded ? HOST_CARD_H : HOST_CARD_MIN_H);
        lv_obj_set_style_pad_left(card, 12, 0);
        lv_obj_set_style_pad_right(card, 12, 0);
        lv_obj_set_style_pad_top(card, 10, 0);
        lv_obj_add_event_cb(card, host_card_clicked_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)s_hw_count);
        s_hw_count++;

        lv_obj_t *name = lv_label_create(card);
        lv_label_set_text(name, hw->machine[0] ? hw->machine : host_label(hw->host));
        lv_obj_set_style_text_font(name, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(name, UI_TEXT, 0);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 0, 0);

        hw->status = lv_label_create(card);
        lv_label_set_text(hw->status, "");
        lv_obj_set_style_text_font(hw->status, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(hw->status, UI_MUTED, 0);
        lv_obj_align(hw->status, LV_ALIGN_TOP_RIGHT, 0, 0);

        /* Barra proporcional: um segmento por status, largura calculada em
           refresh_home. Diz a proporção com qualquer número de sessões; a grade
           do card expandido só mostra as HEAT_CELLS primeiras. */
        lv_obj_t *bar = plain_passive(card);
        lv_obj_set_size(bar, HOST_BAR_W, 8);
        lv_obj_align(bar, LV_ALIGN_TOP_LEFT, 0, 22);
        lv_obj_set_style_bg_color(bar, UI_CELL, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_clip_corner(bar, true, 0);

        /* Detalhes do card expandido: grade e legenda, escondidos juntos. */
        lv_coord_t grid_h = 2 * step - 4;
        hw->details = plain_passive(card);
        lv_obj_set_size(hw->details, LV_PCT(100), grid_h + 4 + 16);
        lv_obj_align(hw->details, LV_ALIGN_TOP_LEFT, 0, 40);
        if (!hw->expanded) {
            lv_obj_add_flag(hw->details, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_t *legend = plain_passive(hw->details);
        lv_obj_set_size(legend, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_align(legend, LV_ALIGN_TOP_LEFT, 0, grid_h + 6);
        lv_obj_set_flex_flow(legend, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(legend, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(legend, 16, 0);
        for (int b = 0; b < STATUS_BUCKETS; b++) {
            lv_color_t color = ui_status_color(BUCKET_STATUS[b]);
            hw->segs[b] = plain_passive(bar);
            lv_obj_set_style_bg_color(hw->segs[b], color, 0);
            lv_obj_set_style_bg_opa(hw->segs[b], LV_OPA_COVER, 0);
            lv_obj_add_flag(hw->segs[b], LV_OBJ_FLAG_HIDDEN);

            hw->legend[b] = lv_label_create(legend);
            lv_label_set_text(hw->legend[b], "");
            lv_obj_set_style_text_font(hw->legend[b], &lv_font_ui_12, 0);
            lv_obj_set_style_text_color(hw->legend[b], color, 0);
            lv_obj_add_flag(hw->legend[b], LV_OBJ_FLAG_HIDDEN);
        }

        for (int c = 0; c < HEAT_CELLS; c++) {
            hw->cells[c] = plain_passive(hw->details);
            lv_obj_set_size(hw->cells[c], cell, cell);
            lv_obj_set_style_radius(hw->cells[c], 3, 0);
            lv_obj_set_style_bg_color(hw->cells[c], UI_CELL, 0);
            lv_obj_set_style_bg_opa(hw->cells[c], LV_OPA_COVER, 0);
            lv_obj_set_pos(hw->cells[c], (c % HEAT_COLS) * step, (c / HEAT_COLS) * step);
        }
    }

    if (s_hw_count == 0) {
        lv_obj_t *empty = lv_label_create(s_host_area);
        lv_label_set_text_fmt(empty, "%s\n%s", T(STR_NO_HOSTS), T(STR_TAP_TO_ADD));
        lv_obj_set_style_text_font(empty, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(empty, UI_MUTED, 0);
    }
}

/** Uma máquina remota apareceu ou sumiu desde que os cards foram montados? */
static bool host_cards_stale(void)
{
    host_widget_t keys[HOST_CARDS_MAX];
    int count = list_host_cards(keys);
    if (count != s_hw_count) {
        return true;
    }
    for (int k = 0; k < count; k++) {
        if (keys[k].host != s_hw[k].host || strcmp(keys[k].machine, s_hw[k].machine) != 0) {
            return true;
        }
    }
    return false;
}

static void build_host_cards(lv_obj_t *parent, lv_coord_t w)
{
    s_host_area_w = w;
    s_host_area = ui_plain(parent);
    lv_obj_set_size(s_host_area, w, ui_landscape() ? avatar_slot_h() : 152);
    lv_obj_set_flex_flow(s_host_area, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_host_area, HOST_CARD_GAP, 0);
    lv_obj_add_flag(s_host_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_host_area, LV_DIR_VER);
    fill_host_cards();
}

static void build_home(void)
{
    /* A tela crua é o pai do dock, e por isso fica sem padding: lv_obj_align
       resolve contra a área de conteúdo do pai, então um padding aqui empurraria
       o próprio dock junto. As margens vivem na coluna, como nas outras telas. */
    s_home = ui_screen();

    lv_obj_t *col = ui_plain(s_home);
    lv_obj_set_size(col, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_top(col, HOME_PAD_TOP, 0);
    lv_obj_set_style_pad_left(col, HOME_PAD_X + UI_DOCK_W, 0);
    lv_obj_set_style_pad_right(col, HOME_PAD_X, 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, HOME_GAP, 0);

    lv_obj_t *hero = ui_plain(col);
    lv_obj_set_size(hero, LV_PCT(100), HOME_HERO_H);

    s_clock = lv_label_create(hero);
    lv_label_set_text(s_clock, "--:--");
    lv_obj_set_style_text_font(s_clock, &lv_font_ui_clock_44, 0);
    lv_obj_set_style_text_color(s_clock, UI_TEXT, 0);
    lv_obj_align(s_clock, LV_ALIGN_LEFT_MID, 0, -8);

    s_date = lv_label_create(hero);
    lv_label_set_text(s_date, T(STR_SYNCING));
    lv_obj_set_style_text_font(s_date, &lv_font_ui_12, 0);
    lv_obj_set_style_text_color(s_date, UI_MUTED, 0);
    lv_obj_align(s_date, LV_ALIGN_LEFT_MID, 2, 20);

    /* do lado oposto ao relógio: é o alerta de decisão pendente */
    s_beacon = ui_icon_btn(hero, LV_SYMBOL_BELL, beacon_clicked_cb, NULL);
    lv_obj_align(s_beacon, LV_ALIGN_RIGHT_MID, 0, -8);
    s_beacon_lbl = lv_obj_get_child(s_beacon, 0);
    lv_obj_set_style_text_color(s_beacon_lbl, UI_BLOCKED, 0);
    lv_obj_add_flag(s_beacon, LV_OBJ_FLAG_HIDDEN);

    /* mesmo canto: quando os dois aparecem, o cadeado fica na ponta */
    s_lock_icon = ui_icon_btn(hero, UI_ICON_LOCK, lock_icon_cb, NULL);
    lv_obj_align(s_lock_icon, LV_ALIGN_RIGHT_MID, 0, -8);
    lv_obj_set_style_text_color(lv_obj_get_child(s_lock_icon, 0), UI_MUTED, 0);
    lv_obj_add_flag(s_lock_icon, LV_OBJ_FLAG_HIDDEN);

    /* Retrato: avatar e cards de host empilham na coluna da própria home.
       Paisagem: o hero continua ocupando a largura toda e os dois blocos
       dividem a faixa abaixo dele, lado a lado. */
    lv_coord_t usable = LV_HOR_RES - UI_DOCK_W - 2 * HOME_PAD_X;
    lv_obj_t *body = col;
    if (ui_landscape()) {
        body = ui_plain(col);
        lv_obj_set_size(body, LV_PCT(100), avatar_slot_h());
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(body, HOME_GAP, 0);
    }

    lv_obj_t *avatar_slot = ui_plain(body);
    lv_obj_set_size(avatar_slot, avatar_slot_w(), avatar_slot_h());
    avatar_create(avatar_slot);

    build_host_cards(body, ui_landscape() ? usable - HOME_GAP - avatar_slot_w()
                                          : usable);
    ui_dock(s_home, UI_TAB_HOME, dock_cb);
}

static void refresh_clock(void)
{
    time_t now;
    time(&now);
    struct tm tm;
    localtime_r(&now, &tm);
    /* antes do SNTP responder o relógio começa em 1970; não mostrar hora falsa */
    if (tm.tm_year < 120) {
        s_last_minute = -1;
        return;
    }
    if (tm.tm_min == s_last_minute) {
        return;
    }
    s_last_minute = tm.tm_min;

    lv_label_set_text_fmt(s_clock, "%02d:%02d", tm.tm_hour, tm.tm_min);
    char date[24];
    i18n_format_date(date, sizeof(date), &tm);
    lv_label_set_text(s_date, date);
}

static void refresh_home(void)
{
    int working = 0;
    int blocked = 0;
    int done = 0;
    for (int i = 0; i < s_ui_agent_count; i++) {
        switch (status_rank(s_ui_agents[i].status)) {
        case 0: blocked++; break;
        case 1: done++;    break;
        case 2: working++; break;
        default: break;
        }
    }

    /* estado do avatar: sem host online = desconectado; senão o pior manda */
    const panel_cfg_t *cfg = panel_cfg_get();
    bool online = false;
    for (int h = 0; h < CFG_MAX_HOSTS; h++) {
        if (cfg->hosts[h].enabled && herdr_model_get_conn(h) == HERDR_CONN_ONLINE) {
            online = true;
            break;
        }
    }
    avatar_state_t st = !online ? AVATAR_ST_DISCONNECTED :
                        blocked ? AVATAR_ST_BLOCKED :
                        done    ? AVATAR_ST_DONE :
                        working ? AVATAR_ST_WORKING : AVATAR_ST_IDLE;
    avatar_set_state(st);
    led_status_set_state(st);   /* a fita do P3 mostra o mesmo estado */
    update_beacon(blocked);

    if (host_cards_stale()) {
        fill_host_cards();
    }
    for (int w = 0; w < s_hw_count; w++) {
        host_widget_t *hw = &s_hw[w];
        herdr_conn_state_t conn = herdr_model_get_conn(hw->host);
        /* Células agrupadas por status, na mesma ordem da barra, para as duas
           lerem igual; o contador e a barra contam todos, a grade só as
           HEAT_CELLS primeiras. machine "" = os do próprio host. */
        int n = 0;
        int count[STATUS_BUCKETS] = {0};
        for (int b = 0; b < STATUS_BUCKETS; b++) {
            for (int i = 0; i < s_ui_agent_count; i++) {
                const herdr_agent_t *a = &s_ui_agents[i];
                if (a->host != hw->host || strcmp(a->machine, hw->machine) != 0 ||
                    status_bucket(a->status) != b) {
                    continue;
                }
                if (n < HEAT_CELLS) {
                    lv_obj_set_style_bg_color(hw->cells[n], ui_status_color(a->status), 0);
                }
                n++;
                count[b]++;
            }
        }
        lv_color_t empty = conn == HERDR_CONN_ONLINE ? UI_CELL : UI_CELL_OFF;
        for (int c = n; c < HEAT_CELLS; c++) {
            lv_obj_set_style_bg_color(hw->cells[c], empty, 0);
        }
        /* Segmentos em pixels, 2 px de vão entre eles; o último visível leva
           o resto da divisão para a barra fechar na ponta arredondada. */
        int visible = 0, last = -1;
        for (int b = 0; b < STATUS_BUCKETS; b++) {
            if (count[b]) {
                visible++;
                last = b;
            }
        }
        lv_coord_t avail = HOST_BAR_W - 2 * (visible > 0 ? visible - 1 : 0);
        lv_coord_t x = 0;
        for (int b = 0; b < STATUS_BUCKETS; b++) {
            if (!count[b]) {
                lv_obj_add_flag(hw->segs[b], LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(hw->legend[b], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            lv_coord_t w = b == last ? HOST_BAR_W - x : avail * count[b] / n;
            lv_obj_set_pos(hw->segs[b], x, 0);
            lv_obj_set_size(hw->segs[b], w, 8);
            lv_obj_clear_flag(hw->segs[b], LV_OBJ_FLAG_HIDDEN);
            x += w + 2;
            lv_label_set_text_fmt(hw->legend[b], "\xE2\x97\x8F %d", count[b]);
            lv_obj_clear_flag(hw->legend[b], LV_OBJ_FLAG_HIDDEN);
        }
        if (conn == HERDR_CONN_ONLINE) {
            lv_label_set_text_fmt(hw->status, "%d %s", n,
                                  n == 1 ? T(STR_AGENT_ONE) : T(STR_AGENT_MANY));
            lv_obj_set_style_text_color(hw->status, UI_IDLE, 0);
        } else if (conn == HERDR_CONN_CONNECTING) {
            lv_label_set_text(hw->status, T(STR_CONNECTING));
            lv_obj_set_style_text_color(hw->status, UI_WORKING, 0);
        } else {
            lv_label_set_text(hw->status, T(STR_OFFLINE));
            lv_obj_set_style_text_color(hw->status, UI_BLOCKED, 0);
        }
    }
}

/* ---------- sessões ---------- */

static void build_sessions(void)
{
    s_sessions = ui_screen();

    lv_obj_t *bar = ui_topbar(s_sessions, T(STR_TAB_SESSIONS), NULL);
    /* em paisagem o dock fica em pé à esquerda: título e lista saem de trás dele */
    lv_obj_set_style_pad_left(bar, UI_TOPBAR_PAD + UI_DOCK_W, 0);
    s_lbl_view = lv_obj_get_child(ui_icon_btn(bar, "", toggle_view_cb, NULL), 0);
    s_lbl_group = lv_obj_get_child(ui_icon_btn(bar, "", toggle_group_cb, NULL), 0);
    s_lbl_sort = lv_obj_get_child(ui_icon_btn(bar, "", toggle_sort_cb, NULL), 0);
    update_toolbar_icons();

    /* Filtros: um botão por status com a contagem; o toque liga/desliga o
       status na lista e no mosaico. Sem rótulo: a cor é a mesma do ponto de
       cada linha, e o "● n" cabe em retrato com 4 lado a lado. */
    lv_obj_t *chips = ui_plain(s_sessions);
    lv_obj_set_size(chips, LV_HOR_RES, SESS_CHIP_H);
    lv_obj_align(chips, LV_ALIGN_TOP_MID, 0, UI_TOPBAR_H);
    lv_obj_set_style_pad_left(chips, UI_PAD + UI_DOCK_W, 0);
    lv_obj_set_style_pad_right(chips, UI_PAD, 0);
    lv_obj_set_flex_flow(chips, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(chips, 4, 0);
    for (int b = 0; b < STATUS_BUCKETS; b++) {
        lv_obj_t *c = lv_btn_create(chips);
        lv_obj_set_height(c, SESS_CHIP_H);
        lv_obj_set_flex_grow(c, 1);
        lv_obj_set_style_radius(c, 8, 0);
        lv_obj_set_style_shadow_width(c, 0, 0);
        lv_obj_set_style_border_width(c, 1, 0);
        lv_obj_set_style_pad_all(c, 0, 0);
        lv_obj_add_event_cb(c, chip_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)b);
        s_chip[b] = c;
        s_chip_lbl[b] = lv_label_create(c);
        lv_obj_set_style_text_font(s_chip_lbl[b], &lv_font_ui_bold_16, 0);
        lv_obj_center(s_chip_lbl[b]);
    }

    s_sess_list = ui_plain(s_sessions);
    lv_obj_set_size(s_sess_list, LV_HOR_RES, LV_VER_RES - SESS_LIST_Y);
    lv_obj_align(s_sess_list, LV_ALIGN_TOP_MID, 0, SESS_LIST_Y);
    lv_obj_set_flex_flow(s_sess_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_sess_list, 4, 0);
    lv_obj_set_style_pad_column(s_sess_list, SESS_TILE_GAP, 0);
    lv_obj_set_style_pad_left(s_sess_list, UI_PAD + UI_DOCK_W, 0);
    lv_obj_set_style_pad_right(s_sess_list, UI_PAD, 0);
    lv_obj_set_style_pad_bottom(s_sess_list, UI_DOCK_H, 0);
    lv_obj_add_flag(s_sess_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_sess_list, LV_DIR_VER);

    ui_dock(s_sessions, UI_TAB_SESSIONS, dock_cb);
}

/** Escreve o tempo decorrido como mm:ss (h:mm:ss acima de uma hora). */
static void set_elapsed_text(lv_obj_t *label, time_t now, uint32_t since)
{
    /* antes do SNTP responder o relógio está em 1970 e a conta não vale nada;
       a mesma guarda cobre um since no futuro por desvio entre os relógios */
    if (now < (time_t)since) {
        lv_label_set_text(label, "");
        return;
    }
    uint32_t s = (uint32_t)(now - (time_t)since);
    /* %02u nos minutos: a Montserrat é proporcional e a largura fixa evita que
       o texto salte a cada mudança de dezena. Os casts são porque no xtensa
       uint32_t é unsigned long e o -Werror=format reclama. */
    if (s >= 3600) {
        lv_label_set_text_fmt(label, "%u:%02u:%02u", (unsigned)(s / 3600),
                              (unsigned)((s / 60) % 60), (unsigned)(s % 60));
    } else {
        lv_label_set_text_fmt(label, "%02u:%02u", (unsigned)(s / 60),
                              (unsigned)(s % 60));
    }
}

/* Cor do medidor de contexto por preenchimento (aviso de compactação). */
static lv_color_t ctx_color(uint8_t pct)
{
    if (pct >= 90) return UI_BLOCKED;   /* vai compactar */
    if (pct >= 70) return UI_WORKING;
    return UI_IDLE;
}

/* Largura útil da linha (coordenadas locais: já descontam o dock e as
 * margens do container-lista, como em DASH_BAR_W). Só é a largura ÚTIL de fato
 * porque add_session_row zera o padding do botão — ver o comentário lá. */
#define SESS_ROW_W (LV_HOR_RES - UI_DOCK_W - 2 * UI_PAD)
/* Respiro lateral: o mesmo dos cards da Dash, que são a outra família de
   blocos com fundo do painel. */
#define SESS_PAD_X 12
#define SESS_DOT   14
#define SESS_TEXT_X (SESS_PAD_X + SESS_DOT + 10)          /* 36 */
#define SESS_BAR_W 60
#define SESS_BAR_H 5
/* Quanto cada elemento da coluna direita tira da largura do texto: ele próprio,
   o respiro até o texto e a margem da linha. "9:59:59" na ui_12 ocupa ~43px. */
#define SESS_BAR_RESERVE  (SESS_BAR_W + 8 + SESS_PAD_X)   /* 80 */
#define SESS_TIME_RESERVE (44 + 8 + SESS_PAD_X)           /* 64 */
/* As duas bases de texto da linha, compartilhadas pelas duas colunas. Antes o
   nome e o cronômetro ficavam em -8 e a sub-linha em +11, com a barra em +16 e
   o percentual em +4 — quatro alturas para duas linhas de texto. */
#define SESS_Y_TOP (-10)
#define SESS_Y_SUB 12

static void add_session_row(int flat_idx, bool multi_acct)
{
    const herdr_agent_t *a = &s_ui_agents[flat_idx];
    /* Só quem está working ganha cronômetro. Mudar de status muda a geração e
       reconstrói a lista, então uma linha registrada aqui continua working até
       ser destruída — não há caso de virar working sem passar por aqui.
       Decidido antes de montar porque a largura do nome depende disso. */
    bool has_timer = strcmp(a->status, "working") == 0 && a->since != 0 &&
                     s_sess_timer_count < HERDR_MAX_AGENTS_TOTAL;

    lv_obj_t *row = lv_btn_create(s_sess_list);
    lv_obj_set_size(row, LV_PCT(100), UI_ROW_H);
    lv_obj_set_style_bg_color(row, UI_PANEL, 0);
    lv_obj_set_style_radius(row, 6, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    /* Load-bearing: o tema dá pad_hor ao botão — 13px em retrato e 16 em
       paisagem (PAD_DEF muda com LV_HOR_RES). Como lv_obj_align posiciona pela
       área de CONTEÚDO, todo orçamento tirado de SESS_ROW_W (a largura externa)
       saía 26/32px otimista, e a sub-linha longa passava por baixo da barra de
       contexto. Continua sendo lv_btn, e não ui_card, pelo realce ao toque que
       o styles->pressed do tema dá de graça. */
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_add_event_cb(row, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)flat_idx);

    lv_obj_t *dot = lv_obj_create(row);
    lv_obj_set_size(dot, SESS_DOT, SESS_DOT);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_bg_color(dot, ui_status_color(a->status), 0);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, SESS_PAD_X, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);

    /* Selo corp/pess (pill): só quando há mais de uma conta entre os agentes
       visíveis e esta linha conhece a sua org. Fica na linha de cima, encostado
       no nome, porque é identidade — mesmo par que o projeto, não metadado
       técnico. Estava na sub-linha e empurrava o texto ~44px à direita, o que
       fazia "org · modelo · effort" truncar em retrato justamente no effort
       (medido: 161px de conteúdo para 144 de espaço). Criado antes do nome
       porque a largura dele desconta este selo. */
    lv_obj_t *chip = NULL;
    lv_coord_t chip_slot = 0;
    if (multi_acct && a->account[0] && a->org[0]) {
        chip = lv_label_create(row);
        lv_label_set_text(chip, T(a->corp ? STR_ACCT_CORP : STR_ACCT_PERSONAL));
        lv_obj_set_style_text_font(chip, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(chip, a->corp ? UI_CORP : UI_MUTED, 0);
        lv_obj_set_style_bg_color(chip, a->corp ? UI_CORP : UI_MUTED, 0);
        lv_obj_set_style_bg_opa(chip, LV_OPA_20, 0);   /* fundo suave, pill discreto */
        lv_obj_set_style_radius(chip, 8, 0);
        lv_obj_set_style_pad_hor(chip, 5, 0);
        lv_obj_set_style_pad_ver(chip, 1, 0);
        lv_obj_update_layout(chip);
        chip_slot = lv_obj_get_width(chip) + 6;
    }

    lv_obj_t *name = lv_label_create(row);
    lv_label_set_text(name, agent_project(a));
    lv_obj_set_style_text_font(name, &lv_font_ui_16, 0);
    lv_obj_set_style_text_color(name, UI_TEXT, 0);
    /* corta o nome longo em vez de deixá-lo passar por baixo do cronômetro;
       sem cronômetro, a linha inteira é dele. Medido com lv_txt_get_size, e não
       com lv_obj_update_layout, porque isto roda em TODA linha: medir o texto é
       O(texto), enquanto atualizar o layout sobe até a tela a cada chamada. */
    lv_coord_t name_max = SESS_ROW_W - SESS_TEXT_X - chip_slot -
                          (has_timer ? SESS_TIME_RESERVE : SESS_PAD_X);
    lv_point_t nsz;
    lv_txt_get_size(&nsz, agent_project(a), &lv_font_ui_16,
                    lv_obj_get_style_text_letter_space(name, LV_PART_MAIN), 0,
                    LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_coord_t name_w = LV_MIN(nsz.x, name_max);
    lv_obj_set_width(name, name_w);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_align(name, LV_ALIGN_LEFT_MID, SESS_TEXT_X, SESS_Y_TOP);
    if (chip) {
        /* encostado no nome real, não numa largura fixa: com nome curto um
           offset fixo deixaria o selo flutuando no meio da linha */
        lv_obj_align(chip, LV_ALIGN_LEFT_MID, SESS_TEXT_X + name_w + 6, SESS_Y_TOP);
    }

    /* Sub-linha: só o que a cor do dot não diz. No máximo três tokens —
       identidade (a org quando há mais de uma conta, o host quando a lista está
       corrida; nenhum dos dois quando ela já está agrupada por host), o modelo
       (ou o agente, quando a ponte não leu o transcript) e o effort. O status
       por extenso saiu daqui: era o dot repetido em palavras. */
    const char *parts[3];
    int np = 0;
    if (multi_acct && a->account[0]) {
        parts[np++] = a->org[0] ? a->org : "conta";
    } else if (!s_group_by_host) {
        parts[np++] = agent_origin(a);
    }
    parts[np++] = a->model[0] ? a->model : a->agent;
    if (a->effort[0]) {
        parts[np++] = a->effort;
    }
    /* 96: o pior caso é host_label devolvendo h->host (47) + " · " + agent (31)
       + " · " + effort (7) + NUL = 92. snprintf devolve o tamanho que QUERIA
       escrever, então o laço para pelo offset antes de a subtração estourar. */
    char subtext[96];
    int off = 0;
    for (int i = 0; i < np && off < (int)sizeof(subtext); i++) {
        off += snprintf(subtext + off, sizeof(subtext) - off, "%s%s",
                        i ? " \xC2\xB7 " : "", parts[i]);
    }

    lv_obj_t *sub = lv_label_create(row);
    lv_label_set_text(sub, subtext);
    lv_obj_set_style_text_font(sub, &lv_font_ui_12, 0);
    lv_obj_set_style_text_color(sub, UI_MUTED, 0);
    /* largura reservada pro medidor de contexto (ou só a margem, sem medidor)
       à direita — nunca deixa o texto passar por baixo dele */
    lv_obj_set_width(sub, SESS_ROW_W - SESS_TEXT_X -
                          (a->context_pct != 255 ? SESS_BAR_RESERVE : SESS_PAD_X));
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_align(sub, LV_ALIGN_LEFT_MID, SESS_TEXT_X, SESS_Y_SUB);

    /* Medidor de contexto: só a barra. O percentual em texto não dizia nada que
       ela já não mostrasse e disputava a coluna direita com o cronômetro. Só
       aparece quando a ponte reportou um valor — sem barra é "sem dado";
       trilho vazio é 0%. */
    if (a->context_pct != 255) {
        lv_obj_t *cbar = lv_bar_create(row);
        lv_obj_set_size(cbar, SESS_BAR_W, SESS_BAR_H);
        lv_obj_align(cbar, LV_ALIGN_RIGHT_MID, -SESS_PAD_X, SESS_Y_SUB);
        lv_obj_set_style_bg_color(cbar, UI_BORDER, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(cbar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(cbar, 2, LV_PART_MAIN);
        lv_obj_set_style_bg_color(cbar, ctx_color(a->context_pct), LV_PART_INDICATOR);
        lv_obj_set_style_radius(cbar, 2, LV_PART_INDICATOR);
        lv_bar_set_range(cbar, 0, 100);
        lv_bar_set_value(cbar, a->context_pct, LV_ANIM_OFF);
    }

    if (has_timer) {
        lv_obj_t *t = lv_label_create(row);
        set_elapsed_text(t, time(NULL), a->since);   /* já nasce com o valor certo */
        lv_obj_set_style_text_font(t, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(t, UI_MUTED, 0);
        lv_obj_align(t, LV_ALIGN_RIGHT_MID, -SESS_PAD_X, SESS_Y_TOP);
        s_sess_timers[s_sess_timer_count].label = t;
        s_sess_timers[s_sess_timer_count].since = a->since;
        s_sess_timer_count++;
    }
}

/**
 * Faz os cronômetros correrem sem depender da geração do modelo.
 *
 * O tick da UI é de 150ms, mas o texto só muda quando vira o segundo.
 */
static void refresh_session_timers(void)
{
    if (s_tab != UI_TAB_SESSIONS || s_detail_open || s_sess_timer_count == 0) {
        return;
    }
    time_t now = time(NULL);
    if (now == s_last_timer_sec) {
        return;
    }
    s_last_timer_sec = now;
    for (int i = 0; i < s_sess_timer_count; i++) {
        set_elapsed_text(s_sess_timers[i].label, now, s_sess_timers[i].since);
    }
}

/* Mosaico: 3 colunas na largura útil da lista. */
#define SESS_TILE_W ((SESS_ROW_W - 2 * SESS_TILE_GAP) / 3)

/**
 * Bloco do mosaico: só o nome e, em working, o cronômetro. O fundo leva a cor
 * do status atenuada (ociosa fica no cinza do painel) para o mosaico ler como
 * o mapa de calor da home; modelo, conta e contexto ficam na lista e no detalhe.
 */
static void add_session_tile(int flat_idx)
{
    const herdr_agent_t *a = &s_ui_agents[flat_idx];
    bool has_timer = strcmp(a->status, "working") == 0 && a->since != 0 &&
                     s_sess_timer_count < HERDR_MAX_AGENTS_TOTAL;
    bool idle = status_bucket(a->status) == STATUS_BUCKETS - 1;

    lv_obj_t *tile = lv_btn_create(s_sess_list);
    lv_obj_set_size(tile, SESS_TILE_W, SESS_TILE_H);
    lv_obj_set_style_bg_color(tile, idle ? UI_PANEL : ui_status_color(a->status), 0);
    lv_obj_set_style_bg_opa(tile, idle ? LV_OPA_COVER : LV_OPA_20, 0);
    lv_obj_set_style_radius(tile, 6, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);
    lv_obj_set_style_pad_all(tile, 0, 0);   /* mesmo motivo de add_session_row */
    lv_obj_add_event_cb(tile, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)flat_idx);

    lv_coord_t y = has_timer ? -8 : 0;
    lv_obj_t *dot = lv_obj_create(tile);
    lv_obj_set_size(dot, 8, 8);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_bg_color(dot, ui_status_color(a->status), 0);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, 8, y);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *name = lv_label_create(tile);
    lv_label_set_text(name, agent_project(a));
    lv_obj_set_style_text_font(name, &lv_font_ui_12, 0);
    lv_obj_set_style_text_color(name, UI_TEXT, 0);
    /* altura de uma linha: sem ela o LONG_DOT quebra o nome em vez de cortar */
    lv_obj_set_size(name, SESS_TILE_W - 22 - 6, lv_font_get_line_height(&lv_font_ui_12));
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_align(name, LV_ALIGN_LEFT_MID, 22, y);

    if (has_timer) {
        lv_obj_t *t = lv_label_create(tile);
        set_elapsed_text(t, time(NULL), a->since);
        lv_obj_set_style_text_font(t, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(t, UI_MUTED, 0);
        lv_obj_align(t, LV_ALIGN_LEFT_MID, 22, 9);
        s_sess_timers[s_sess_timer_count].label = t;
        s_sess_timers[s_sess_timer_count].since = a->since;
        s_sess_timer_count++;
    }
}

static void add_session_item(int flat_idx, bool multi_acct)
{
    if (s_view_grid) {
        add_session_tile(flat_idx);
    } else {
        add_session_row(flat_idx, multi_acct);
    }
}

/** Contagem e aparência dos filtros: ligado ganha a borda na cor do status. */
static void update_chips(void)
{
    int count[STATUS_BUCKETS] = {0};
    for (int i = 0; i < s_ui_agent_count; i++) {
        count[status_bucket(s_ui_agents[i].status)]++;
    }
    for (int b = 0; b < STATUS_BUCKETS; b++) {
        bool on = s_filter & (1u << b);
        lv_color_t color = ui_status_color(BUCKET_STATUS[b]);
        lv_label_set_text_fmt(s_chip_lbl[b], "\xE2\x97\x8F %d", count[b]);
        lv_obj_set_style_text_color(s_chip_lbl[b], on ? color : UI_MUTED, 0);
        lv_obj_set_style_bg_color(s_chip[b], on ? UI_PANEL : UI_BG, 0);
        lv_obj_set_style_border_color(s_chip[b], on ? color : UI_BORDER, 0);
    }
}

/**
 * Preenche `out` com os índices dos agentes a exibir.
 *
 * host < 0 pega todos; machine != NULL fica só com os daquela máquina ("" =
 * os do próprio host). Só entra quem passa no filtro de status. No modo prioridade os bloqueados sobem, mantendo a
 * ordem original entre iguais (ordenação estável por seleção).
 */
static int collect_agents(int host, const char *machine, int *out, int max)
{
    int n = 0;
    for (int i = 0; i < s_ui_agent_count && n < max; i++) {
        if ((host < 0 || s_ui_agents[i].host == host) &&
            (!machine || strcmp(s_ui_agents[i].machine, machine) == 0) &&
            (s_filter & (1u << status_bucket(s_ui_agents[i].status)))) {
            out[n++] = i;
        }
    }
    if (s_sort_priority) {
        for (int i = 1; i < n; i++) {
            int key = out[i];
            int rank = status_rank(s_ui_agents[key].status);
            int j = i - 1;
            while (j >= 0 && status_rank(s_ui_agents[out[j]].status) > rank) {
                out[j + 1] = out[j];
                j--;
            }
            out[j + 1] = key;
        }
    }
    return n;
}

static void add_section_label(lv_obj_t *parent, const char *text, const char *right,
                              lv_color_t right_color)
{
    lv_obj_t *sec = ui_plain(parent);
    lv_obj_set_size(sec, LV_PCT(100), 22);

    lv_obj_t *l = lv_label_create(sec);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_ui_12, 0);
    lv_obj_set_style_text_color(l, UI_MUTED, 0);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 4, 0);

    if (right) {
        lv_obj_t *r = lv_label_create(sec);
        lv_label_set_text(r, right);
        lv_obj_set_style_text_font(r, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(r, right_color, 0);
        lv_obj_align(r, LV_ALIGN_RIGHT_MID, -4, 0);
    }
}

static void add_muted_line(const char *text)
{
    lv_obj_t *l = lv_label_create(s_sess_list);
    lv_obj_set_width(l, LV_PCT(100));   /* no mosaico, linha própria */
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_ui_12, 0);
    lv_obj_set_style_text_color(l, UI_MUTED, 0);
}

static void rebuild_session_rows(void)
{
    lv_obj_clean(s_sess_list);
    /* os labels foram destruídos junto com as linhas; add_session_row reabastece */
    s_sess_timer_count = 0;
    s_last_timer_sec = 0;
    const panel_cfg_t *cfg = panel_cfg_get();
    int order[HERDR_MAX_AGENTS_TOTAL];
    update_chips();
    /* mosaico quebra em linhas; seção e aviso ocupam 100% e ficam sozinhos */
    lv_obj_set_flex_flow(s_sess_list, s_view_grid ? LV_FLEX_FLOW_ROW_WRAP
                                                  : LV_FLEX_FLOW_COLUMN);

    /* multi_acct: há >1 conta distinta entre os agentes visíveis? calculado
       uma vez ao reconstruir a lista, análogo ao multi da Dash. Contas vazias
       (desconhecidas) não contam para a comparação. */
    bool multi_acct = false;
    {
        const char *first = NULL;
        for (int i = 0; i < s_ui_agent_count; i++) {
            if (!s_ui_agents[i].account[0]) {
                continue;
            }
            if (!first) {
                first = s_ui_agents[i].account;
            } else if (strcmp(s_ui_agents[i].account, first) != 0) {
                multi_acct = true;
                break;
            }
        }
    }

    int enabled = 0;
    for (int h = 0; h < CFG_MAX_HOSTS; h++) {
        enabled += cfg->hosts[h].enabled;
    }
    if (enabled == 0) {
        add_muted_line(T(STR_NO_HOSTS));
        add_muted_line(T(STR_TAP_TO_ADD));
        return;
    }

    if (!s_group_by_host) {
        int n = collect_agents(-1, NULL, order, HERDR_MAX_AGENTS_TOTAL);
        if (n == 0) {
            add_muted_line(s_ui_agent_count ? T(STR_FILTERED_OUT) : T(STR_NO_SESSIONS));
        }
        for (int i = 0; i < n; i++) {
            add_session_item(order[i], multi_acct);
        }
        return;
    }

    for (int h = 0; h < CFG_MAX_HOSTS; h++) {
        if (!cfg->hosts[h].enabled) {
            continue;
        }
        herdr_conn_state_t conn = herdr_model_get_conn(h);
        const char *conn_text = conn == HERDR_CONN_ONLINE ? T(STR_ONLINE) :
                                conn == HERDR_CONN_CONNECTING ? T(STR_CONNECTING) : T(STR_OFFLINE);
        lv_color_t conn_color = conn == HERDR_CONN_ONLINE ? UI_IDLE :
                                conn == HERDR_CONN_CONNECTING ? UI_WORKING : UI_BLOCKED;
        add_section_label(s_sess_list, host_label(h), conn_text, conn_color);
        int n = collect_agents(h, "", order, HERDR_MAX_AGENTS_TOTAL);
        for (int i = 0; i < n; i++) {
            add_session_item(order[i], multi_acct);
        }
        int shown = n;
        bool any_agent = false;   /* sem filtro: o host tem alguma sessão? */
        for (int i = 0; i < s_ui_agent_count && !any_agent; i++) {
            any_agent = s_ui_agents[i].host == h;
        }
        /* Uma seção por máquina que o Herdr do host espelha, na ordem em que
           aparece; o status é o da conexão com o host, que é por onde ela vem. */
        for (int i = 0; i < s_ui_agent_count; i++) {
            const herdr_agent_t *a = &s_ui_agents[i];
            if (a->host != h || !a->machine[0]) {
                continue;
            }
            bool seen = false;
            for (int j = 0; j < i && !seen; j++) {
                seen = s_ui_agents[j].host == h &&
                       strcmp(s_ui_agents[j].machine, a->machine) == 0;
            }
            if (seen) {
                continue;
            }
            int m = collect_agents(h, a->machine, order, HERDR_MAX_AGENTS_TOTAL);
            if (m == 0) {
                continue;   /* tudo dela fora do filtro: nem o cabeçalho */
            }
            add_section_label(s_sess_list, a->machine, conn_text, conn_color);
            for (int k = 0; k < m; k++) {
                add_session_item(order[k], multi_acct);
            }
            shown += m;
        }
        if (shown == 0) {
            add_muted_line(any_agent ? T(STR_FILTERED_OUT) :
                           conn == HERDR_CONN_ONLINE ? T(STR_NO_SESSIONS)
                                                     : T(STR_WAITING_BRIDGE));
        }
    }
}

/* ---------- dash ---------- */

/* Medidas da tela "Dashboards" no Claude Design (projeto herdr-assist). */
#define DASH_PAD_TOP    10  /* padding superior do card */
#define DASH_PAD_X      12  /* padding lateral do card */
#define DASH_PAD_BOTTOM 12
/* Slot quadrado do logo: cobre as DUAS linhas do cabeçalho (título em ui_14,
   line_height 18, + 3 de respiro + e-mail em ui_12, line_height 16). Era 26,
   da época em que o cabeçalho tinha uma linha só. */
#define DASH_LOGO       37
#define DASH_TXT_H      17  /* altura da linha de texto de um limite */
#define DASH_BAR_H      12
/* margem 11 + texto + respiro 6 + barra: passo de um bloco de limite */
#define DASH_ROW_BLOCK  (11 + DASH_TXT_H + 6 + DASH_BAR_H)
/* onde o primeiro bloco começa, logo abaixo do cabeçalho do card */
#define DASH_ROWS_Y     (DASH_PAD_TOP + DASH_LOGO)
/* altura de uma linha do card de custo: valor em bold_16 (19px) + respiro */
#define COST_ROW_H      22
#define DASH_BAR_W      (LV_HOR_RES - UI_DOCK_W - 2 * UI_PAD - 2 * DASH_PAD_X)
/* largura do título (nome/host/conta) até o slot do plano, para o e-mail
   longo truncar em vez de invadir o canto direito do card */
#define DASH_NAME_MAX_W (LV_HOR_RES - DASH_LOGO - 4 * DASH_PAD_X - 60)
/* Linha do e-mail: a coluna do texto inteira, já que o plano fica na linha de
   cima. Derivada como DASH_BAR_W (conta o dock e o pad da lista), ao contrário
   de DASH_NAME_MAX_W, que é do tempo do cabeçalho de uma linha só. Dá 246px em
   retrato — "wallacysferreira@gmail.com" ocupa 171. */
#define DASH_ACCT_MAX_W (LV_HOR_RES - UI_DOCK_W - 2 * UI_PAD - 2 * DASH_PAD_X \
                         - DASH_LOGO - 8)
/* Título: a coluna do texto menos o plano à direita ("Max 20x" ocupa 50px na
   ui_12) e o respiro. Sem esse teto o label passaria por baixo do plano. */
#define DASH_TITLE_MAX_W (LV_HOR_RES - UI_DOCK_W - 2 * UI_PAD - 2 * DASH_PAD_X \
                          - DASH_LOGO - 8 - 58)

/** Reconstrói uma página só se algo mudou desde a última vez. */
static void dash_rebuild_page(dash_page_t page)
{
    if (!s_page_dirty[page]) {
        return;
    }
    s_page_dirty[page] = false;
    if (page == DASH_PAGE_USAGE) {
        rebuild_dash_cards();
    } else {
        rebuild_activity();
    }
}

/**
 * Bolinhas e título acompanhando a posição contínua do carrossel.
 *
 * Sai de graça: com full_refresh o quadro inteiro já está sendo repintado a
 * cada passo do arraste, então mexer na cor de dois pontos de 8px não custa
 * quadro nenhum. Só cor — largura entra no grupo LAYOUT_REFR e cobraria um
 * passe de flex na topbar por quadro.
 */
static void dash_track(void)
{
    lv_coord_t w = lv_obj_get_content_width(s_dash_tv);
    if (w <= 0) {
        return;
    }
    int32_t t = (lv_obj_get_scroll_x(s_dash_tv) * 255) / w;   /* 0 = uso, 255 = atividade */
    t = LV_CLAMP(0, t, 255);
    /* lv_color_mix(c1, c2, mix): mix = 255 devolve c1 */
    lv_obj_set_style_bg_color(s_dash_dot[DASH_PAGE_USAGE],
                              lv_color_mix(UI_MUTED, UI_TEXT, (uint8_t)t), 0);
    lv_obj_set_style_bg_color(s_dash_dot[DASH_PAGE_ACTIVITY],
                              lv_color_mix(UI_TEXT, UI_MUTED, (uint8_t)t), 0);

    /* O título vira na metade do caminho. Só quando muda: lv_label_set_text
       suja o layout e remexeria o flex da topbar a cada quadro. */
    dash_page_t p = (t >= 128) ? DASH_PAGE_ACTIVITY : DASH_PAGE_USAGE;
    if (p != s_dash_title_page) {
        s_dash_title_page = p;
        lv_label_set_text(s_dash_title, p == DASH_PAGE_ACTIVITY ? T(STR_TAB_ACTIVITY)
                                                                : T(STR_TAB_DASH));
    }
}

static void dash_tv_cb(lv_event_t *e)
{
    switch (lv_event_get_code(e)) {
    case LV_EVENT_SCROLL_BEGIN: {
        /* Dois emissores. Com param != NULL é o lv_obj_scroll_by oferecendo a
           lv_anim_t antes de iniciá-la: o padrão satura em 400ms, que sob
           full_refresh são uns seis quadros de tela cheia e lê como travado. */
        lv_anim_t *a = lv_event_get_param(e);
        if (a) {
            lv_anim_set_time(a, 200);
            break;
        }
        /* param NULL: o dedo começou a arrastar e o carrossel ainda não se
           moveu, então a página que entra está inteira fora do quadro (nada a
           invalidar) e o dedo está garantidamente na que sai — nunca sobre o
           que estamos prestes a apagar. É o único instante seguro. */
        dash_rebuild_page(s_dash_page == DASH_PAGE_USAGE ? DASH_PAGE_ACTIVITY
                                                         : DASH_PAGE_USAGE);
        break;
    }
    case LV_EVENT_SCROLL:
        dash_track();
        break;
    default:   /* LV_EVENT_VALUE_CHANGED: o tileview já escolheu o tile alvo */
        s_dash_page = (lv_tileview_get_tile_act(s_dash_tv) == s_activity_list)
                          ? DASH_PAGE_ACTIVITY : DASH_PAGE_USAGE;
        break;
    }
}

/**
 * Veste um tile com o que antes era a lista da aba: o tile É a lista.
 *
 * Sem set_size nem align de propósito — o tile já nasce do tamanho do
 * carrossel e com o x gravado pelo construtor; realinhar aqui empilharia os
 * dois no mesmo lugar.
 */
static void dash_tile_setup(lv_obj_t *tile, lv_coord_t pad_row, lv_coord_t pad_top)
{
    lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tile, pad_row, 0);
    lv_obj_set_style_pad_top(tile, pad_top, 0);
    lv_obj_set_style_pad_left(tile, UI_PAD + UI_DOCK_W, 0);
    lv_obj_set_style_pad_right(tile, UI_PAD, 0);
    lv_obj_set_style_pad_bottom(tile, UI_DOCK_H, 0);
    /* Restringir ao eixo vertical é o que entrega o arraste horizontal ao
       carrossel: sem isto o tile aceita as duas direções e rouba o gesto assim
       que qualquer filho transbordar um pixel para o lado. */
    lv_obj_set_scroll_dir(tile, LV_DIR_VER);
}

static void build_dash(void)
{
    s_dash = ui_screen();
    lv_obj_t *bar = ui_topbar(s_dash, T(STR_TAB_DASH), &s_dash_title);
    lv_obj_set_style_pad_left(bar, UI_TOPBAR_PAD + UI_DOCK_W, 0);

    /* As bolinhas encostam à direita sozinhas: o título tem flex_grow. Container
       próprio porque o pad_column da topbar é largo demais entre pontos de 8. */
    lv_obj_t *dots = ui_plain(bar);
    lv_obj_set_size(dots, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(dots, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(dots, 6, 0);
    for (int i = 0; i < DASH_PAGE_COUNT; i++) {
        lv_obj_t *d = ui_plain(dots);
        lv_obj_set_size(d, 8, 8);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(d, i == 0 ? UI_TEXT : UI_MUTED, 0);
        s_dash_dot[i] = d;
    }

    s_dash_tv = lv_tileview_create(s_dash);
    /* Estilo e tamanho ANTES do primeiro tile: o construtor do tile grava a
       posição em pixels a partir da largura útil do pai, e nenhum resize
       posterior a recalcula. Errar aqui desalinha o encaixe das páginas. */
    lv_obj_set_style_pad_all(s_dash_tv, 0, 0);
    lv_obj_set_style_border_width(s_dash_tv, 0, 0);
    /* o tema veste o tileview como se fosse tela, num cinza que não é o nosso */
    lv_obj_set_style_bg_color(s_dash_tv, UI_BG, 0);
    lv_obj_set_scrollbar_mode(s_dash_tv, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(s_dash_tv, LV_HOR_RES, LV_VER_RES - UI_TOPBAR_H);
    lv_obj_align(s_dash_tv, LV_ALIGN_TOP_MID, 0, UI_TOPBAR_H);

    s_dash_list     = lv_tileview_add_tile(s_dash_tv, 0, 0, LV_DIR_RIGHT);
    s_activity_list = lv_tileview_add_tile(s_dash_tv, 1, 0, LV_DIR_LEFT);
    dash_tile_setup(s_dash_list, 8, 0);
    dash_tile_setup(s_activity_list, 6, 6);

    lv_obj_add_event_cb(s_dash_tv, dash_tv_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(s_dash_tv, dash_tv_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(s_dash_tv, dash_tv_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* o tile ativo só é apontado no primeiro encaixe; sem isto nasce nulo */
    lv_obj_set_tile_id(s_dash_tv, 0, 0, LV_ANIM_OFF);
    s_dash_page = s_dash_title_page = DASH_PAGE_USAGE;

    ui_dock(s_dash, UI_TAB_DASH, dock_cb);
}

static void fmt_dur(char *buf, size_t size, uint32_t sec)
{
    if (sec == 0) {
        buf[0] = '\0';
    } else if (sec < 60) {
        snprintf(buf, size, "%us", (unsigned)sec);
    } else if (sec < 3600) {
        snprintf(buf, size, "%umin", (unsigned)(sec / 60));
    } else {
        snprintf(buf, size, "%uh%02u", (unsigned)(sec / 3600),
                 (unsigned)((sec % 3600) / 60));
    }
}

/* Linha de evento na mesma gramática da aba Sessões: a cor mora no marcador,
   o conteúdo fica em UI_TEXT e o acessório em UI_MUTED à direita. Sem card —
   o feed chega a 64 eventos e lê melhor corrido do que fatiado. */
#define ACT_ROW_W  (LV_HOR_RES - UI_DOCK_W - 2 * UI_PAD)
#define ACT_ROW_H  38
#define ACT_TEXT_X 22   /* dot de 10px em x=4, mais o respiro */

static void add_activity_row(const activity_event_t *e, time_t now, bool multi_host)
{
    lv_color_t color;
    const char *verb;
    switch (e->type) {
    case ACT_BLOCKED:
        color = UI_BLOCKED; verb = T(STR_EV_BLOCKED);
        break;
    case ACT_DONE:
        /* teal, o mesmo que ui_status_color dá a "done" nas Sessões */
        color = UI_DONE;    verb = T(STR_EV_DONE);
        break;
    default:
        color = UI_WORKING; verb = T(STR_EV_STARTED);
        break;
    }

    lv_obj_t *row = ui_plain(s_activity_list);
    /* Sem RAM a LVGL devolve NULL em silêncio (lv_mem_alloc não faz assert),
       e daqui para baixo são dezenas de chamadas que o usam sem checar. Parar
       aqui transforma "acabou a memória" em algumas linhas a menos no feed,
       em vez de um panic no meio do rebuild. */
    if (!row) {
        return;
    }
    lv_obj_set_size(row, LV_PCT(100), ACT_ROW_H);
    /* Nada aqui se clica, e não ser clicável mantém o alvo do toque no tile —
       que a reconstrução não apaga. Antes isso vinha de graça, porque a linha
       era um label; ui_plain devolve um objeto comum, que nasce clicável. */
    lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *dot = lv_obj_create(row);
    lv_obj_set_size(dot, 10, 10);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_shadow_width(dot, 0, 0);
    lv_obj_set_style_bg_color(dot, color, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, 4, -7);

    /* A hora vai à direita, como todo metadado do painel. A largura dela sai
       do orçamento do título, para o corte cair no texto e não sobre ela. */
    char when[16];
    lv_coord_t reserve = UI_PAD;
    if (fmt_when(when, sizeof(when), now, e->epoch)) {
        lv_obj_t *w = lv_label_create(row);
        lv_label_set_text(w, when);
        lv_obj_set_style_text_font(w, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(w, UI_MUTED, 0);
        lv_obj_align(w, LV_ALIGN_RIGHT_MID, -4, -7);
        reserve = 52;
    }

    lv_obj_t *head = lv_label_create(row);
    lv_label_set_text_fmt(head, "%s \xC2\xB7 %s", e->project, verb);
    lv_obj_set_style_text_font(head, &lv_font_ui_14, 0);
    lv_obj_set_style_text_color(head, UI_TEXT, 0);
    lv_obj_set_width(head, ACT_ROW_W - ACT_TEXT_X - reserve);
    lv_label_set_long_mode(head, LV_LABEL_LONG_DOT);
    lv_obj_align(head, LV_ALIGN_LEFT_MID, ACT_TEXT_X, -7);

    /* quem fez, em qual máquina (só quando há mais de uma) e quanto levou */
    char dur[16];
    fmt_dur(dur, sizeof(dur), e->dur);
    char host[40] = "";
    char len[24] = "";
    if (multi_host) {
        snprintf(host, sizeof(host), " \xC2\xB7 %s", host_label(e->host));
    }
    if (dur[0]) {
        snprintf(len, sizeof(len), " \xC2\xB7 %s", dur);
    }
    lv_obj_t *sub = lv_label_create(row);
    lv_label_set_text_fmt(sub, "%s%s%s", e->agent, host, len);
    lv_obj_set_style_text_font(sub, &lv_font_ui_12, 0);
    lv_obj_set_style_text_color(sub, UI_MUTED, 0);
    lv_obj_set_width(sub, ACT_ROW_W - ACT_TEXT_X - UI_PAD);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_align(sub, LV_ALIGN_LEFT_MID, ACT_TEXT_X, 9);
}

/** Abre um dia com o balanço dele à direita, no cabeçalho das Sessões. */
static void add_day_header(const activity_event_t *ev, int n, time_t now)
{
    time_t et = (time_t)ev[0].epoch;
    struct tm etm;
    struct tm ntm;
    localtime_r(&et, &etm);
    localtime_r(&now, &ntm);
    const char *label = (etm.tm_year == ntm.tm_year && etm.tm_yday == ntm.tm_yday)
                            ? T(STR_TODAY) : i18n_weekday(etm.tm_wday);

    /* Contador zerado some em vez de virar "0": o dia em que nada bloqueou não
       precisa dizer isso. */
    activity_summary_t sm = activity_summarize(ev, n, 0);
    char started[12] = "";
    char blocked[12] = "";
    char done[12] = "";
    char active[24] = "";   /* "  ·  " são 6 bytes; fmt_dur cabe em 15 + NUL */
    if (sm.started) {
        snprintf(started, sizeof(started), "\xE2\x97\x8F%u  ", (unsigned)sm.started);
    }
    if (sm.blocked) {
        snprintf(blocked, sizeof(blocked), LV_SYMBOL_BELL "%u  ", (unsigned)sm.blocked);
    }
    if (sm.done) {
        snprintf(done, sizeof(done), LV_SYMBOL_OK "%u", (unsigned)sm.done);
    }
    if (sm.active_secs) {
        char d[16];
        fmt_dur(d, sizeof(d), sm.active_secs);
        snprintf(active, sizeof(active), "  \xC2\xB7  %s", d);
    }
    char right[64];
    snprintf(right, sizeof(right), "%s%s%s%s", started, blocked, done, active);
    add_section_label(s_activity_list, label, right, UI_MUTED);
}

static void rebuild_activity(void)
{
    lv_obj_clean(s_activity_list);

    /* estático: só a task da LVGL mexe, e 64 eventos são ~3 KB fora da stack */
    static activity_event_t ev[ACTIVITY_CAP];
    int n = activity_log_get(ev, ACTIVITY_CAP);
    if (n == 0) {
        lv_obj_t *empty = lv_label_create(s_activity_list);
        lv_label_set_text(empty, T(STR_NO_ACTIVITY));
        lv_obj_set_style_text_font(empty, &lv_font_ui_14, 0);
        lv_obj_set_style_text_color(empty, UI_MUTED, 0);
        return;
    }

    time_t now = time(NULL);
    struct tm ntm;
    localtime_r(&now, &ntm);
    /* Sem relógio sincronizado não há dia a que pendurar os eventos, e fmt_when
       já se cala sozinho: a lista sai corrida, sem cabeçalhos. */
    bool clock_ok = ntm.tm_year >= 120;

    /* A máquina só é dita quando há mais de uma, como na Dash e nas Sessões. */
    bool multi_host = false;
    for (int i = 1; i < n; i++) {
        if (ev[i].host != ev[0].host) {
            multi_host = true;
            break;
        }
    }

    /* Os eventos chegam do mais recente ao mais antigo, então cada troca de dia
       abre uma seção nova com o balanço daquele dia. */
    int i = 0;
    while (i < n) {
        int j = n;
        if (clock_ok && ev[i].epoch != 0) {
            struct tm dtm;
            time_t dt = (time_t)ev[i].epoch;
            localtime_r(&dt, &dtm);
            for (j = i + 1; j < n; j++) {
                struct tm ktm;
                time_t kt = (time_t)ev[j].epoch;
                localtime_r(&kt, &ktm);
                if (ktm.tm_yday != dtm.tm_yday || ktm.tm_year != dtm.tm_year) {
                    break;
                }
            }
            add_day_header(&ev[i], j - i, now);
        }
        for (int k = i; k < j; k++) {
            add_activity_row(&ev[k], now, multi_host);
        }
        i = j;
    }
}

/** Cor da barra por nível de uso: verde, âmbar, laranja, vermelho. */
static lv_color_t limit_color(uint8_t pct)
{
    if (pct < 50) return UI_IDLE;
    if (pct < 65) return UI_WORKING;
    if (pct < 80) return UI_LIMIT_HIGH;
    return UI_BLOCKED;
}

/**
 * Escreve um instante de forma curta: hora se a menos de 24h, senão o dia da
 * semana. Devolve false (e buf vazio) sem SNTP sincronizado ou sem instante —
 * melhor omitir do que mostrar hora calculada sobre relógio de 1970.
 */
static bool fmt_when(char *buf, size_t size, time_t now, uint32_t t)
{
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year < 120 || t == 0) {
        buf[0] = '\0';
        return false;
    }
    time_t tt = (time_t)t;
    struct tm wtm;
    localtime_r(&tt, &wtm);
    long diff = (long)(tt > now ? tt - now : now - tt);
    if (diff < 24 * 3600) {
        snprintf(buf, size, "%02d:%02d", wtm.tm_hour, wtm.tm_min);
    } else {
        snprintf(buf, size, "%s", i18n_weekday(wtm.tm_wday));
    }
    return true;
}

/** Logo do provedor, ou NULL para um nome que ainda não tem arte. */
static const lv_img_dsc_t *provider_logo(const char *name)
{
    if (strcmp(name, "Claude") == 0) return &logo_claude;
    if (strcmp(name, "Codex") == 0)  return &logo_codex;
    return NULL;
}

static void add_limits_card(const herdr_limits_t *l, bool show_host)
{
    time_t now = time(NULL);
    int n = l->row_count;
    /* Cabeçalho de duas linhas quando a conta precisa aparecer: título e
       contagem em cima, e-mail e plano embaixo. O e-mail inteiro cabe nessa
       linha própria, que é o que o pill + org nunca conseguiram na linha do
       título — com o host no nome o orçamento ficava negativo. */
    bool two_line = l->account[0] != '\0';
    /* altura fixa por fórmula: LV_SIZE_CONTENT com filhos alinhados é armadilha
       no 8.4. A linha de "sem atualizar" cobra a margem de 8 mais a própria
       altura de texto. */
    lv_coord_t h = (lv_coord_t)(DASH_ROWS_Y + n * DASH_ROW_BLOCK +
                                (l->ok ? 0 : 8 + 14) + DASH_PAD_BOTTOM);

    lv_obj_t *card = ui_card(s_dash_list, 10);
    lv_obj_set_size(card, LV_PCT(100), h);

    /* slot do logo: mesmo fundo da tela, para o ícone ficar num recorte */
    lv_obj_t *slot = lv_obj_create(card);
    lv_obj_set_size(slot, DASH_LOGO, DASH_LOGO);
    lv_obj_set_style_radius(slot, 7, 0);
    lv_obj_set_style_bg_color(slot, UI_BG, 0);
    lv_obj_set_style_border_width(slot, 1, 0);
    lv_obj_set_style_border_color(slot, UI_BORDER, 0);
    lv_obj_set_style_shadow_width(slot, 0, 0);
    lv_obj_set_style_pad_all(slot, 0, 0);
    lv_obj_clear_flag(slot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(slot, LV_ALIGN_TOP_LEFT, DASH_PAD_X, DASH_PAD_TOP);

    const lv_img_dsc_t *logo = provider_logo(l->name);
    if (logo) {
        lv_obj_t *img = lv_img_create(slot);
        lv_img_set_src(img, logo);
        lv_obj_center(img);
    }

    lv_obj_t *name = lv_label_create(card);
    if (show_host) {
        lv_label_set_text_fmt(name, "%s \xC2\xB7 %s", host_label(l->host), l->name);
    } else {
        lv_label_set_text(name, l->name);
    }
    lv_obj_set_style_text_font(name, &lv_font_ui_14, 0);
    lv_obj_set_style_text_color(name, UI_TEXT, 0);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(name, DASH_TITLE_MAX_W);
    /* com duas linhas o título sobe para o topo do slot; com uma, fica
       centralizado nele como sempre */
    lv_obj_align_to(name, slot,
                    two_line ? LV_ALIGN_OUT_RIGHT_TOP : LV_ALIGN_OUT_RIGHT_MID,
                    8, 0);

    if (two_line) {
        lv_obj_t *acct = lv_label_create(card);
        lv_label_set_text(acct, l->account);
        lv_obj_set_style_text_font(acct, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(acct, UI_MUTED, 0);
        /* e-mail fora do comum ainda trunca no fim, mas na linha inteira isso
           só acontece passando de ~34 caracteres */
        lv_label_set_long_mode(acct, LV_LABEL_LONG_DOT);
        lv_obj_set_width(acct, DASH_ACCT_MAX_W);
        lv_obj_align_to(acct, name, LV_ALIGN_OUT_BOTTOM_LEFT, 0, 3);
    }

    if (l->plan[0]) {
        lv_obj_t *plan = lv_label_create(card);
        lv_label_set_text(plan, l->plan);
        lv_obj_set_style_text_font(plan, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(plan, UI_MUTED, 0);
        /* na linha do título: com duas linhas acompanha o topo, com uma fica
           centralizado na altura do slot (align-items:center do design) */
        lv_obj_align(plan, LV_ALIGN_TOP_RIGHT, -DASH_PAD_X,
                     two_line ? DASH_PAD_TOP + 2
                              : DASH_PAD_TOP + (DASH_LOGO - 14) / 2);
    }

    for (int i = 0; i < n; i++) {
        const herdr_limit_row_t *r = &l->rows[i];
        lv_coord_t y = (lv_coord_t)(DASH_ROWS_Y + 11 + i * DASH_ROW_BLOCK);

        /* consumo esperado: onde a barra estaria no ritmo linear da janela */
        bool has_window = (r->window_s > 0 && (time_t)r->resets_at > now);
        int expected = 0;
        if (has_window) {
            uint32_t remaining = (uint32_t)((time_t)r->resets_at - now);
            if (remaining > r->window_s) remaining = r->window_s;
            expected = (int)(((uint32_t)(r->window_s - remaining) * 100u) / r->window_s);
        }

        lv_obj_t *lab = lv_label_create(card);
        lv_label_set_text(lab, r->label);
        lv_obj_set_style_text_font(lab, &lv_font_ui_14, 0);
        lv_obj_set_style_text_color(lab, UI_TEXT, 0);
        lv_obj_align(lab, LV_ALIGN_TOP_LEFT, DASH_PAD_X, y);

        /* o reset ancora na direita e o percentual encosta nele: são fontes e
           cores diferentes, então não cabem num label só */
        char when[12];
        lv_obj_t *rst = NULL;
        if (fmt_when(when, sizeof(when), now, r->resets_at) && (time_t)r->resets_at > now) {
            rst = lv_label_create(card);
            lv_label_set_text_fmt(rst, LV_SYMBOL_RIGHT " %s", when);
            lv_obj_set_style_text_font(rst, &lv_font_ui_12, 0);
            lv_obj_set_style_text_color(rst, UI_MUTED, 0);
            lv_obj_align(rst, LV_ALIGN_TOP_RIGHT, -DASH_PAD_X, y + 2);
        }
        lv_obj_t *val = lv_label_create(card);
        lv_label_set_text_fmt(val, "%u%%", (unsigned)r->pct);
        lv_obj_set_style_text_font(val, &lv_font_ui_14, 0);
        lv_obj_set_style_text_color(val, UI_TEXT, 0);
        if (rst) {
            lv_obj_align_to(val, rst, LV_ALIGN_OUT_LEFT_MID, -5, -1);
        } else {
            lv_obj_align(val, LV_ALIGN_TOP_RIGHT, -DASH_PAD_X, y);
        }

        /* A cor é o CALOR: quanto do teto já foi. O ritmo é a sombra atrás,
           então a cor não precisa mais dizer as duas coisas — antes ela ficava
           verde a 58% só porque a janela ainda tinha folga, escondendo que o
           consumo já passava da metade. */
        lv_color_t fill = limit_color(r->pct);
        lv_coord_t bar_y = (lv_coord_t)(y + DASH_TXT_H + 6);

        /* Duas barras sobrepostas. A de trás desenha a trilha e, no mesmo tom
           da da frente porém esmaecido, até onde o consumo estaria no ritmo
           linear da janela — a sombra do esperado. A da frente é o consumo
           real, com a trilha transparente para não tapar a sombra.
           Um filho do bar não serviria: a LVGL desenha os filhos depois de
           todas as partes, então ele ficaria POR CIMA do indicador. */
        lv_obj_t *ghost = lv_bar_create(card);
        lv_obj_set_size(ghost, DASH_BAR_W, DASH_BAR_H);
        lv_obj_align(ghost, LV_ALIGN_TOP_MID, 0, bar_y);
        lv_obj_set_style_bg_color(ghost, UI_BORDER, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(ghost, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(ghost, DASH_BAR_H / 2, LV_PART_MAIN);
        lv_obj_set_style_bg_color(ghost, fill, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(ghost, LV_OPA_40, LV_PART_INDICATOR);
        lv_obj_set_style_radius(ghost, DASH_BAR_H / 2, LV_PART_INDICATOR);
        lv_bar_set_range(ghost, 0, 100);
        /* sem janela conhecida não há esperado: fica só a trilha, como antes */
        lv_bar_set_value(ghost, has_window ? expected : 0, LV_ANIM_OFF);

        lv_obj_t *bar = lv_bar_create(card);
        lv_obj_set_size(bar, DASH_BAR_W, DASH_BAR_H);
        lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, bar_y);
        lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, LV_PART_MAIN);
        /* sem sobrescrever, o tema default pinta o indicador na cor primária
           e anima cada mudança de valor */
        lv_obj_set_style_bg_color(bar, fill, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
        lv_obj_set_style_radius(bar, DASH_BAR_H / 2, LV_PART_INDICATOR);
        lv_bar_set_range(bar, 0, 100);
        lv_bar_set_value(bar, r->pct, LV_ANIM_OFF);
    }

    if (!l->ok) {
        /* âmbar, não muted: o estado degradado é justamente o que precisa
           aparecer */
        char when[12];
        lv_obj_t *st = lv_label_create(card);
        if (fmt_when(when, sizeof(when), now, l->stale_since)) {
            lv_label_set_text_fmt(st, T(STR_STALE_SINCE), when);
        } else {
            lv_label_set_text(st, T(STR_STALE));
        }
        lv_obj_set_style_text_font(st, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(st, UI_WORKING, 0);
        lv_obj_align(st, LV_ALIGN_TOP_LEFT, DASH_PAD_X,
                     (lv_coord_t)(DASH_ROWS_Y + n * DASH_ROW_BLOCK + 8));
    }
}

static void rebuild_dash_cards(void)
{
    lv_obj_clean(s_dash_list);

    /* card de custo: só aparece depois do primeiro payload "cost" da ponte
       (versões antigas da ponte nunca mandam, então o card some de vez) */
    herdr_cost_t cost;
    if (herdr_model_get_cost(&cost)) {
        /* mesma anatomia dos cards de conta: slot de logo à esquerda, título na
           mesma linha, e as linhas de valor começando abaixo do slot */
        lv_obj_t *cc = ui_card(s_dash_list, 10);
        lv_obj_set_size(cc, LV_PCT(100), (lv_coord_t)(DASH_ROWS_Y + 3 * COST_ROW_H
                                                      + DASH_PAD_BOTTOM));

        lv_obj_t *slot = lv_obj_create(cc);
        lv_obj_set_size(slot, DASH_LOGO, DASH_LOGO);
        lv_obj_set_style_radius(slot, 7, 0);
        lv_obj_set_style_bg_color(slot, UI_BG, 0);
        lv_obj_set_style_border_width(slot, 1, 0);
        lv_obj_set_style_border_color(slot, UI_BORDER, 0);
        lv_obj_set_style_shadow_width(slot, 0, 0);
        lv_obj_set_style_pad_all(slot, 0, 0);
        lv_obj_clear_flag(slot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_align(slot, LV_ALIGN_TOP_LEFT, DASH_PAD_X, DASH_PAD_TOP);
        /* não há logo de custo: o cifrão é o símbolo, e sai da própria fonte */
        lv_obj_t *sym = lv_label_create(slot);
        lv_label_set_text(sym, "$");
        lv_obj_set_style_text_font(sym, &lv_font_ui_bold_20, 0);
        lv_obj_set_style_text_color(sym, UI_MUTED, 0);
        lv_obj_center(sym);

        lv_obj_t *title = lv_label_create(cc);
        lv_label_set_text(title, T(STR_COST_TITLE));   /* "Custo · estimativa" */
        lv_obj_set_style_text_font(title, &lv_font_ui_14, 0);
        lv_obj_set_style_text_color(title, UI_TEXT, 0);
        lv_obj_align_to(title, slot, LV_ALIGN_OUT_RIGHT_MID, 8, 0);

        const char *labs[3] = {T(STR_COST_NOW), T(STR_COST_WEEK), T(STR_COST_LIFE)};
        const uint32_t cents[3] = {cost.now_cents, cost.week_cents, cost.life_cents};
        const char *legacy[3] = {cost.now, cost.week, cost.life};
        for (int i = 0; i < 3; i++) {
            lv_obj_t *l = lv_label_create(cc);
            lv_label_set_text(l, labs[i]);
            lv_obj_set_style_text_font(l, &lv_font_ui_12, 0);
            lv_obj_set_style_text_color(l, UI_MUTED, 0);
            lv_obj_align(l, LV_ALIGN_TOP_LEFT, DASH_PAD_X,
                         (lv_coord_t)(DASH_ROWS_Y + i * COST_ROW_H + 4));

            /* centavos da ponte nova: formatar aqui, no idioma do painel.
               Sem eles, exibir a string que a ponte antiga já mandou pronta. */
            char money[16];
            if (cost.has_cents) {
                money_fmt(money, sizeof(money), cents[i], i18n_lang() == LANG_PT);
            } else {
                snprintf(money, sizeof(money), "%s", legacy[i]);
            }
            lv_obj_t *v = lv_label_create(cc);
            lv_label_set_text(v, money[0] ? money : "—");
            /* o valor é o conteúdo da linha: peso maior que o do rótulo */
            lv_obj_set_style_text_font(v, &lv_font_ui_bold_16, 0);
            lv_obj_set_style_text_color(v, UI_TEXT, 0);
            lv_obj_align(v, LV_ALIGN_TOP_RIGHT, -DASH_PAD_X,
                         (lv_coord_t)(DASH_ROWS_Y + i * COST_ROW_H));
        }
    }

    s_ui_limit_count = herdr_model_get_limits(
        s_ui_limits, HERDR_MAX_PROVIDERS * CFG_MAX_HOSTS);
    if (s_ui_limit_count == 0) {
        lv_obj_t *l = lv_label_create(s_dash_list);
        lv_label_set_text(l, T(STR_NO_USAGE));
        lv_obj_set_style_text_font(l, &lv_font_ui_12, 0);
        lv_obj_set_style_text_color(l, UI_MUTED, 0);
        return;
    }
    /* com um host os cards falam por si; com mais, o título ganha o host.
       Começa no 0 porque o próprio primeiro card pode ser mesclado — sem o
       shared, Claude em duas máquinas e Codex em uma reportariam todos host 0
       e o Codex perderia o prefixo que merece. */
    bool multi = false;
    for (int i = 0; i < s_ui_limit_count; i++) {
        multi |= s_ui_limits[i].shared ||
                 s_ui_limits[i].host != s_ui_limits[0].host;
    }
    for (int i = 0; i < s_ui_limit_count; i++) {
        /* A conta vai em todo card que a conhece: com linha própria o e-mail
           não disputa espaço com o título, então não há por que escondê-lo
           quando só existe uma conta — ele diz de quem é o consumo.
           Card mesclado é da CONTA, não de uma máquina: sem prefixo de host. */
        add_limits_card(&s_ui_limits[i], multi && !s_ui_limits[i].shared);
    }
}

/* ---------- detalhe ---------- */

static lv_obj_t *make_action_btn(lv_obj_t *parent, const char *label,
                                 lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_flex_grow(btn, 1);
    lv_obj_set_height(btn, ACTION_BAR_H - 8);
    lv_obj_set_style_bg_color(btn, UI_BG, 0);
    lv_obj_set_style_radius(btn, 6, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_font(l, &lv_font_ui_14, 0);
    lv_obj_set_style_text_color(l, UI_TEXT, 0);
    lv_obj_center(l);
    return btn;
}

static void build_detail(void)
{
    s_detail = ui_screen();

    lv_obj_t *bar = ui_topbar(s_detail, NULL, NULL);
    ui_icon_btn(bar, LV_SYMBOL_LEFT, back_clicked_cb, NULL);

    s_detail_title = lv_label_create(bar);
    lv_label_set_text(s_detail_title, "");
    lv_obj_set_style_text_font(s_detail_title, &lv_font_ui_bold_20, 0);
    lv_obj_set_style_text_color(s_detail_title, UI_TEXT, 0);
    lv_label_set_long_mode(s_detail_title, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(s_detail_title, 1);

    s_detail_dot = lv_obj_create(bar);
    lv_obj_set_size(s_detail_dot, 12, 12);
    lv_obj_set_style_radius(s_detail_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_detail_dot, 0, 0);
    lv_obj_clear_flag(s_detail_dot, LV_OBJ_FLAG_SCROLLABLE);

    s_term_cont = lv_obj_create(s_detail);
    lv_obj_set_size(s_term_cont, LV_HOR_RES, LV_VER_RES - UI_TOPBAR_H - ACTION_BAR_H);
    lv_obj_align(s_term_cont, LV_ALIGN_TOP_MID, 0, UI_TOPBAR_H);
    lv_obj_set_style_bg_color(s_term_cont, UI_TERM_BG, 0);
    lv_obj_set_style_border_width(s_term_cont, 0, 0);
    lv_obj_set_style_radius(s_term_cont, 0, 0);
    lv_obj_set_style_pad_all(s_term_cont, 8, 0);

    s_term_view = term_view_create(s_term_cont);
    term_view_set_scroll_cb(s_term_view, term_scrolled_cb);

    lv_obj_t *actions = ui_plain(s_detail);
    lv_obj_set_size(actions, LV_HOR_RES, ACTION_BAR_H);
    lv_obj_align(actions, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(actions, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(actions, UI_PANEL, 0);
    lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(actions, 4, 0);
    lv_obj_set_style_pad_column(actions, 4, 0);

    make_action_btn(actions, "Esc", action_key_cb, "Escape");
    make_action_btn(actions, LV_SYMBOL_UP, action_key_cb, "Up");
    make_action_btn(actions, LV_SYMBOL_DOWN, action_key_cb, "Down");
    make_action_btn(actions, LV_SYMBOL_NEW_LINE, action_key_cb, "Enter");
    make_action_btn(actions, "C-c", action_key_cb, "C-c");
    make_action_btn(actions, LV_SYMBOL_EYE_OPEN, action_focus_cb, NULL);
    make_action_btn(actions, LV_SYMBOL_KEYBOARD, action_prompt_cb, NULL);
}

static void refresh_detail(void)
{
    if (!s_detail_open) {
        return;
    }
    for (int i = 0; i < s_ui_agent_count; i++) {
        if (s_ui_agents[i].host == s_detail_host &&
            strcmp(s_ui_agents[i].pane_id, s_detail_pane) == 0) {
            lv_obj_set_style_bg_color(s_detail_dot, ui_status_color(s_ui_agents[i].status), 0);
            break;
        }
    }
    /* buffer grande fora da pilha (task da LVGL tem 8KB): PSRAM, alocado 1x.
       Seguro porque esta função roda exclusivamente na task da LVGL. */
    static char *raw;
    if (!raw) {
        raw = heap_caps_malloc(HERDR_CONTENT_LEN, MALLOC_CAP_SPIRAM);
        if (!raw) {
            raw = malloc(HERDR_CONTENT_LEN);
        }
        if (!raw) {
            return;
        }
    }
    static uint32_t seq;
    char pane_id[HERDR_ID_LEN];
    int host;
    /* o dedup mora no model (seq): snapshot repetido nem chega aqui */
    if (herdr_model_get_pane_content(pane_id, sizeof(pane_id), &host,
                                     raw, HERDR_CONTENT_LEN, &seq) &&
        host == s_detail_host &&
        strcmp(pane_id, s_detail_pane) == 0) {
        term_view_set_ansi(s_term_view, raw);
    }
}

/* ---------- teclado ---------- */

static void build_keyboard_overlay(void)
{
    s_kb_overlay = ui_screen();

    s_kb_ta = lv_textarea_create(s_kb_overlay);
    lv_obj_set_size(s_kb_ta, LV_HOR_RES - 16, 76);
    lv_obj_align(s_kb_ta, LV_ALIGN_TOP_MID, 0, 8);
    lv_textarea_set_placeholder_text(s_kb_ta, T(STR_PROMPT_PH));
    lv_obj_set_style_text_font(s_kb_ta, &lv_font_ui_14, 0);
    lv_obj_set_style_bg_color(s_kb_ta, UI_PANEL, 0);
    lv_obj_set_style_border_color(s_kb_ta, UI_BORDER, 0);

    s_keyboard = lv_keyboard_create(s_kb_overlay);
    lv_obj_set_size(s_keyboard, LV_HOR_RES, LV_VER_RES / 2);
    lv_obj_set_style_text_font(s_keyboard, &lv_font_ui_16, 0);
    herdr_kb_setup(s_keyboard);
    lv_keyboard_set_textarea(s_keyboard, s_kb_ta);
    lv_obj_add_event_cb(s_keyboard, kb_event_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_keyboard, kb_event_cb, LV_EVENT_CANCEL, NULL);
}

/* ---------- laço da UI ---------- */

/**
 * true enquanto um dedo arrasta algum objeto rolável.
 *
 * Reconstruir nessa janela apaga o objeto que está sob o dedo, e a LVGL
 * responde a isso zerando o alvo do arraste — sem avisar quem estava rolando.
 * O carrossel para entre duas páginas e só volta ao lugar no toque seguinte.
 */
static bool ui_drag_active(void)
{
    for (lv_indev_t *in = lv_indev_get_next(NULL); in; in = lv_indev_get_next(in)) {
        if (lv_indev_get_scroll_obj(in) != NULL) {
            return true;
        }
    }
    return false;
}

/* Tick próprio, e não o virar do minuto de refresh_clock: aquele só anda com o
   SNTP sincronizado, e é justamente num painel sem relógio que este log faz
   falta. 400 ticks de 150ms = 1 minuto. */
#define HEAP_LOG_TICKS 400

/**
 * O maior bloco livre junto do total é o que separa fragmentação de
 * esgotamento: a UI destrói e recria centenas de objetos a cada mudança do
 * modelo, e o total pode parecer saudável quando nenhum bloco já serve.
 */
static void log_heap(void)
{
    if (++s_heap_tick < HEAP_LOG_TICKS) {
        return;
    }
    s_heap_tick = 0;
    ESP_LOGI(TAG, "heap interna: %u livres, maior bloco %u (mínimo %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
}

static void ui_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    log_heap();
    refresh_clock();
    /* antes do early-out por geração: o cronômetro corre com o relógio, não
       com as mudanças de estado, e esse return é o caminho da maioria dos ticks */
    refresh_session_timers();
    refresh_lock_icon();   /* o prazo vence pelo tempo, não pelo modelo */
#ifdef HERDR_DEV_SHOT
    /* comandos de scripts/dev_shot.py: navegar sem tocar na tela e capturar */
    char cmd = dev_shot_take_cmd();
    if (cmd == 'p') {
        dev_shot_dump();
    } else if (cmd == 'h' || cmd == 's' || cmd == 'd') {
        show_tab(cmd == 'h' ? UI_TAB_HOME : cmd == 's' ? UI_TAB_SESSIONS : UI_TAB_DASH);
    } else if (cmd == 'v') {
        toggle_view_cb(NULL);
    } else if (cmd == 'x' && s_hw_count) {
        host_card_toggle(&s_hw[0]);
    } else if (cmd >= '0' && cmd < '0' + STATUS_BUCKETS) {
        s_filter ^= (uint8_t)(1u << (cmd - '0'));
        rebuild_session_rows();
    }
#endif

    if (s_detail_open && ++s_poll_tick >= DETAIL_POLL_TICKS) {
        s_poll_tick = 0;
        /* a geometria vai junto: a ponte trava a sessão no tamanho da tela, e
           as 40 linhas lidas dão o histórico rolável acima dela */
        int cols, rows;
        term_view_fit(s_term_view, &cols, &rows);
        herdr_conn_read_pane(s_detail_host, s_detail_pane, 40, cols, rows);
    }

    uint32_t gen = herdr_model_generation();
    if (gen == s_last_generation) {
        return;
    }
    /* Sem consumir a geração: o próximo tick, 150ms depois, refaz assim que o
       dedo sair da tela. Vale para todas as listas, não só o carrossel — a
       rolagem das sessões e do terminal também morria quando a ponte
       empurrava dados no meio de um arraste. */
    if (ui_drag_active()) {
        return;
    }
    s_last_generation = gen;

    s_ui_agent_count = herdr_model_get_agents(s_ui_agents, HERDR_MAX_AGENTS_TOTAL);
    refresh_home();
    if (s_tab == UI_TAB_SESSIONS && !s_detail_open) {
        rebuild_session_rows();
    }
    /* Só a página à vista; a vizinha fica marcada e se resolve quando o dedo
       começa a trazê-la, ainda fora do quadro. */
    s_page_dirty[DASH_PAGE_USAGE]    = true;
    s_page_dirty[DASH_PAGE_ACTIVITY] = true;
    if (s_tab == UI_TAB_DASH) {
        dash_rebuild_page(s_dash_page);
    }
    refresh_detail();
}

void herdr_ui_init(void)
{
    ui_theme_init();
    lockscreen_init();

    build_home();
    build_sessions();
    build_dash();
    build_detail();
    build_keyboard_overlay();
    herdr_ui_settings_init(dock_cb);

    rebuild_session_rows();
    refresh_home();
    refresh_lock_icon();
    show_tab(UI_TAB_HOME);

    /* 150ms: o tick quase sempre sai no early-out por geração; o que importa
       é encurtar a janela entre o push da ponte e o refresh da tela. */
    lv_timer_create(ui_timer_cb, 150, NULL);
#ifdef HERDR_DEV_SHOT
    dev_shot_init();
#endif
}
