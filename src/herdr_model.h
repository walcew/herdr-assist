/**
 * @file
 * @brief Modelo de estado do herdr-assist: agentes por host, com acesso thread-safe.
 *
 * As tasks de conexão (uma por host) escrevem; a task da LVGL lê. Um contador
 * de geração permite à UI detectar mudanças sem callback cruzando threads.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "panel_cfg.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Por host. A ponte manda todos e o excedente some calado, então o teto
 * precisa cobrir quem roda dezenas de sessões. Cada unidade custa ~1 KB de RAM
 * interna (modelo, parse e UI × CFG_MAX_HOSTS); o Cardputer, sem PSRAM,
 * baixa via -D no platformio.ini. */
#ifndef HERDR_MAX_AGENTS
#define HERDR_MAX_AGENTS      32
#endif
#define HERDR_MAX_AGENTS_TOTAL (HERDR_MAX_AGENTS * CFG_MAX_HOSTS)
#define HERDR_ID_LEN          24
#define HERDR_NAME_LEN        32
#define HERDR_STATUS_LEN      16
/* 40 linhas de terminal com SGR (cores) e box-drawing: ~6KB típicos na
 * amostra real; a ponte capa em 12000 antes de enviar. Buffer em PSRAM. */
#define HERDR_CONTENT_LEN     12288
#define HERDR_MAX_PROVIDERS   8    /* cards de uso por host: provedor × conta */
#define HERDR_MAX_LIMIT_ROWS  4    /* janelas de limite por provedor */

typedef struct {
    char    pane_id[HERDR_ID_LEN];
    char    agent[HERDR_NAME_LEN];    /* claude, codex, ... */
    char    project[HERDR_NAME_LEN];  /* basename do cwd */
    char    status[HERDR_STATUS_LEN]; /* idle | working | blocked | unknown */
    char    workspace_id[HERDR_ID_LEN];
    /* Máquina de origem quando o agente roda em outra máquina que o Herdr do
     * host espelha (nome amigável, ex. "WalcewAir"); "" = o próprio host.
     * Aí o project vem com o código dela na frente ("WAL/bnmp"). */
    char    machine[16];
    uint8_t host;                     /* índice em panel_cfg hosts[] */
    /* Epoch em que a ponte viu o agente entrar em "working"; 0 nos demais
     * status. A API do Herdr não expõe tempo algum, então quem carimba é ela. */
    uint32_t since;
    char    account[33];   /* e-mail da conta (config-dir); "" se desconhecida */
    char    model[16];     /* modelo curto p/ exibição; "" desconhecido */
    /* Nível de esforço da sessão ("low".."max"), do mesmo transcript que o
     * modelo. String e não enum de propósito: é campo novo do Claude Code
     * (CLI >= 2.1.234) e um enum fechado descartaria calado um nível futuro.
     * "" no Codex e em CLI anterior — ausência é caminho normal. */
    char    effort[8];
    char    org[24];       /* org (domínio sem sufixo); "" desconhecido */
    uint8_t context_pct;   /* 0-100; 255 = desconhecido */
    bool    corp;          /* true = corporativa, false = pessoal */
} herdr_agent_t;

/* Uma janela de limite de uso ("5h", "7d", "7d Fable"...). Os 20 bytes do
 * label acomodam o pior caso da ponte: 16 de texto + elipse de 3 + NUL. */
typedef struct {
    char     label[20];
    uint8_t  pct;        /* 0-100 */
    uint32_t resets_at;  /* epoch em que a janela zera; 0 = desconhecido */
    uint32_t window_s;   /* tamanho da janela em segundos; 0 = desconhecido */
} herdr_limit_row_t;

/* Uso de limites de um provedor de IA, coletado pela ponte (aba Dash).
 * Os textos chegam prontos para exibir; o firmware não interpreta nada. */
typedef struct {
    char     name[12];      /* "Claude", "Codex" */
    char     plan[16];      /* "Max 20x", "Plus" */
    bool     ok;            /* false = coleta falhando, valores são os últimos bons */
    uint32_t stale_since;   /* epoch do último sucesso quando !ok; 0 caso contrário */
    uint8_t  row_count;
    herdr_limit_row_t rows[HERDR_MAX_LIMIT_ROWS];
    uint8_t  host;          /* índice em panel_cfg hosts[] */
    char    org[24];         /* domínio sem sufixo; "" desconhecido */
    bool    corp;            /* true = corporativa */
    /* Preenchido pelo merge por conta na leitura, nunca pelo parser: a mesma
       conta foi vista em mais de um host, então o card é da conta e não de uma
       máquina. Cabe no padding que já existia (sizeof não muda). */
    bool    shared;
    uint8_t agents;          /* agentes desta conta */
    uint8_t agents_working;  /* quantos working */
    char    account[33];   /* e-mail da conta; distingue contas do mesmo provedor */
} herdr_limits_t;

/* Custo agregado de uso reportado pela ponte (aba Dash).
 *
 * Os centavos são a fonte de verdade: quem formata é o painel (money_fmt), que
 * conhece o idioma configurado. As strings são o caminho legado — ponte antiga
 * só manda elas, já formatadas em pt-BR, e aí não há o que fazer além de
 * exibir. `has_cents` diz qual dos dois vale. */
typedef struct {
    char now[16];   /* legado: "~US$ 4,20" pronto da ponte */
    char week[16];
    char life[16];
    uint32_t now_cents;
    uint32_t week_cents;
    uint32_t life_cents;
    bool has_cents; /* ponte mandou os centavos: formatar no painel */
    bool valid;     /* false até chegar o primeiro payload cost */
} herdr_cost_t;

typedef enum {
    HERDR_CONN_OFFLINE = 0,   /* sem Wi-Fi ou ponte fora */
    HERDR_CONN_CONNECTING,
    HERDR_CONN_ONLINE,
} herdr_conn_state_t;

void herdr_model_init(void);

/* --- Escrita (tasks de conexão; host = índice do slot) --- */
void herdr_model_set_agents(int host, const herdr_agent_t *agents, int count);
/* content é sanitizado in-place (glifos sem cobertura na fonte) antes de copiar */
void herdr_model_set_pane_content(int host, const char *pane_id, char *content);
void herdr_model_set_conn(int host, herdr_conn_state_t state);
void herdr_model_set_limits(int host, const herdr_limits_t *limits, int count);
void herdr_model_set_cost(int host, const herdr_cost_t *cost);

/* --- Leitura (task LVGL) --- */
/** Copia os agentes de todos os hosts (agrupados por host); retorna o total. */
int herdr_model_get_agents(herdr_agent_t *out, int max);
/**
 * Copia os limites de todos os hosts, colapsando as entradas da mesma conta
 * (limite de uso é da conta, não da máquina — ver limits_merge.h). Retorna o
 * total já mesclado; `shared` marca os cards que vieram de mais de um host.
 */
int herdr_model_get_limits(herdr_limits_t *out, int max);
/** Soma o custo de todas as máquinas em *out; false se nenhuma reportou ainda. */
bool herdr_model_get_cost(herdr_cost_t *out);
/**
 * Copia o conteúdo de pane só se a sequência mudou desde *seq_inout (dedup:
 * snapshot repetido não repinta — com full_refresh, cada repintura custa um
 * quadro inteiro no QSPI). Devolve false sem copiar caso contrário.
 */
bool herdr_model_get_pane_content(char *pane_id, size_t id_size, int *host,
                                  char *content, size_t content_size,
                                  uint32_t *seq_inout);
herdr_conn_state_t herdr_model_get_conn(int host);
/** Incrementa a cada escrita; a UI compara para saber se redesenha. */
uint32_t herdr_model_generation(void);

#ifdef __cplusplus
}
#endif
