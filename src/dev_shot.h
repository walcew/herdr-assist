#pragma once

/* Captura de tela de desenvolvimento; ver dev_shot.c. */
#ifdef HERDR_DEV_SHOT
void dev_shot_init(void);
char dev_shot_take_cmd(void);   /* 0 = nenhum comando pendente */
void dev_shot_dump(void);
#endif
