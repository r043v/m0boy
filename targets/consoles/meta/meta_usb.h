/* USB CDC-ACM device of the Gamebuino META (meta_usb.c), with META_USB. */
#ifndef META_USB_H
#define META_USB_H

#include <stdint.h>
#include <sam.h>

#ifdef __cplusplus
extern "C" {
#endif

void meta_usb_init(void);
void meta_usb_stop(void); /* detach, before the loader takes over */
void meta_usb_write(const void *data, unsigned n);
/* In META_USB_MODE=3 the exclusive SD mode reuses CDC endpoint buffers. */
UsbDeviceDescriptor *meta_usb_msc_descriptors(void);
uint8_t *meta_usb_msc_packet(unsigned index);
/* Set by the 1200-baud touch: the frontend saves, then calls
 * meta_reset_to_bootloader (meta_startup.c does it after a second if the
 * frontend does not get to it). */
extern volatile uint8_t meta_usb_bootloader_request;
/* Debugging from the host (tools/meta-usb.py): pad bits it presses, ORed
 * into meta_pad_read; the PCs SysTick interrupted: [0] counts them, sample
 * n is at [1 + n % META_USB_PROF_SAMPLES]. */
#define META_USB_PROF_SAMPLES 32
extern volatile uint8_t meta_usb_buttons;
/* -DMETA_USB_PLAY=1: input replay over USB, one entry per pad read
 * (tools/meta-usb.py play).  The host fills queue[head % size] and advances
 * head, the pad read advances tail; late counts the reads that found the
 * queue empty while armed. */
#define META_USB_PLAY_SIZE 64
typedef struct { uint32_t armed, head, tail, late; uint8_t queue[META_USB_PLAY_SIZE]; } MetaUsbPlay;
extern volatile MetaUsbPlay meta_usb_play;
extern volatile uint32_t meta_usb_prof[1 + META_USB_PROF_SAMPLES];
void meta_reset_to_bootloader(void);

#ifdef __cplusplus
}
#endif

#endif
