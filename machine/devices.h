/* devices.h - internal interfaces between the chips of machine/. */
#ifndef PC_DEVICES_H
#define PC_DEVICES_H

#include "pc.h"

/* pc.c: memory as seen by DMA, interrupt controller, scheduling */
uint8_t pc_mem_rd(pc_t *pc, uint32_t addr);
void    pc_mem_wr(pc_t *pc, uint32_t addr, uint8_t v);
void    pic_request(pc_t *pc, int irq);   /* rising edge on IRQ line */
void    pc_schedule(pc_t *pc);            /* recompute pc->next_event */
void    pc_speaker_update(pc_t *pc);

/* pc.c: 8237 */
unsigned dma_transfer(pc_t *pc, int ch, uint8_t *buf, unsigned len, int *tc);
void     dma_refresh(pc_t *pc, uint32_t transfers);

/* pit.c: 8253 */
void     pit_reset(pc_t *pc);
void     pit_sync(pc_t *pc);
uint8_t  pit_read(pc_t *pc, uint16_t port);
void     pit_write(pc_t *pc, uint16_t port, uint8_t v);
void     pit_gate(pc_t *pc, int ch, int level);
uint64_t pit_next_event(const pc_t *pc);

/* paging.c: map page p (resident or paged in) and return it */
uint8_t *paging_map(pc_t *pc, unsigned p, int write);

/* ega.c */
void    ega_reset(pc_t *pc);
uint8_t ega_mem_read(pc_t *pc, uint32_t off);
void    ega_mem_write(pc_t *pc, uint32_t off, uint8_t v);
uint8_t ega_io_read(pc_t *pc, uint16_t port);
void    ega_io_write(pc_t *pc, uint16_t port, uint8_t v);

/* fdc.c: NEC 765 */
void    fdc_reset(pc_t *pc);
uint8_t fdc_read(pc_t *pc, uint16_t port);
void    fdc_write(pc_t *pc, uint16_t port, uint8_t v);
void    fdc_complete(pc_t *pc);

#endif
