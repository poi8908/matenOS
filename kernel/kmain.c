#include "ata.h"
#include "fs.h"
#include "gfx.h"
#include "gui.h"
#include "idt.h"
#include "io.h"
#include "keyboard.h"
#include "mouse.h"
#include "net.h"
#include "pic.h"
#include "serial.h"
#include "timer.h"

static void splash(void)
{
    uint32_t start;

    gfx_clear(0x00081018);
    gfx_text(140, 120, "hello,matenOS!", 0x006EE7A8, 3);
    gfx_text(170, 180, "a 32-bit operating system written in C", 0x00C0D0E0, 1);
    gfx_text(226, 214, "starting graphical shell...", 0x00607080, 1);
    gfx_blit();

    start = timer_ticks();
    while (timer_ticks() - start < 120)
        cpu_hlt();
}

void kmain(void)
{
    serial_init();
    gfx_init();
    ata_init();
    fs_init();

    idt_init();
    pic_remap();
    timer_init();
    keyboard_init();
    mouse_init();
    net_init();
    net_arp_probe();
    net_ping_gateway();
    net_sntp_sync();

#if 0
    {
        char page[2048];
        int n = net_http_get("example.com", 80, "/", page, sizeof(page));
        int i;
        serial_write("http test n=");
        if (n < 0) serial_putc('-');
        if (n < 0) n = -n;
        if (n > 99) { serial_putc('0' + (n / 100) % 10); }
        serial_putc('0' + (n / 10) % 10);
        serial_putc('0' + n % 10);
        serial_putc('\n');
        for (i = 0; i < 160 && page[i]; i++)
            serial_putc(page[i]);
        serial_putc('\n');
    }
#endif

    if (!gfx_ready) {
        serial_write("no graphics mode\n");
        for (;;)
            cpu_hlt();
    }

    serial_write("[ ok ] GUI initialized\n");
    cpu_sti();

    splash();
    gui_run();
}
