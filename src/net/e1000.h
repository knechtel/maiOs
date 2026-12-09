#ifndef MAIOS_E1000_H
#define MAIOS_E1000_H

#include <stdint.h>

int e1000_link_up(void);
int e1000_init(uint8_t mac[6]);
int e1000_send(const uint8_t *frame, uint16_t length);
int e1000_receive(uint8_t *frame, uint16_t capacity);
/* Linha de interrupção PCI (registro 0x3C) ou 0. */
uint8_t e1000_irq_line(void);
/* Liga/desliga as interrupções de recepção e link. */
void e1000_irq_enable(void);
void e1000_irq_disable(void);
/* Lê (e assim limpa) as causas pendentes (ICR); 0 se a interrupção não era
 * da placa. */
uint32_t e1000_irq_ack(void);
/* Há quadro recebido esperando no anel? */
int e1000_rx_pending(void);

#endif
