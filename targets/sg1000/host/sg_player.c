/* Native SG-1000 player: same tested bus/CPU/VDP/PSG as generated projects. */
#include "sg1000.h"
#include <SDL.h>
#include "sg_input.h"
#include "pc_frontend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef SG_EMBEDDED_ROM
#include "sg_embedded_rom.h"
#endif
static uint8_t cart_ram[SG_CART_RAM_SIZE];
static uint32_t pixels[SG_WIDTH*SG_HEIGHT];
static SDL_AudioDeviceID device;
static double speed_percent(unsigned frames,uint64_t elapsed,uint64_t frequency){
    return elapsed?(double)frames*59736.0/3579545.0*(double)frequency/(double)elapsed*100.0:0.0;
}
static void row(void *ctx,unsigned y,const uint8_t *p){
    (void)ctx;for(unsigned x=0;x<SG_WIDTH;x++)pixels[y*SG_WIDTH+x]=0xff000000u|sg1000_palette[p[x]&15];
}
static void frame(void *ctx){
    (void)ctx;machine.stop=1;uint8_t buffer[512];int16_t both[1024];unsigned n=sg1000_audio_available();
    if(n>sizeof(buffer))n=sizeof(buffer);
    sg1000_audio_render(buffer,n);
    for(unsigned i=0;i<n;i++)both[2*i]=both[2*i+1]=(int16_t)((buffer[i]-128)*256);
    pc_audio_queue(device,both,n*2,22050);
}
/* '*' is the console's Select/Pause and needs the key events (sg_input.h) */
static int watch_keys(void *input,SDL_Event *event){sg_input_event(input,event);return 1;}
static int screenshot(const char *path){
    FILE *f=fopen(path,"wb");if(!f)return 0;fprintf(f,"P6\n256 192\n255\n");
    for(unsigned i=0;i<SG_WIDTH*SG_HEIGHT;i++){
        uint8_t rgb[]={pixels[i]>>16,pixels[i]>>8,pixels[i]};
        if(fwrite(rgb,1,3,f)!=3){fclose(f);return 0;}
    }
    return fclose(f)==0;
}
static char *drop_cartridge(PcFrontend *pc){
    SDL_SetWindowTitle(pc->window,"SG-1000 — déposez une cartouche .sg dans la fenêtre");
    pc_frontend_present(pc,pixels,SG_WIDTH,SG_HEIGHT,SG_WIDTH);
    SDL_EventState(SDL_DROPFILE,SDL_ENABLE);
    SDL_Event event;
    while(SDL_WaitEvent(&event)){
        if(event.type==SDL_DROPFILE)return event.drop.file; /* SDL-owned allocation */
        if(event.type==SDL_QUIT||(event.type==SDL_KEYDOWN&&event.key.keysym.sym==SDLK_ESCAPE))return 0;
    }
    return 0;
}
static void usage(void){
    puts("Usage: sg1000_play [cartridge.sg] [--frames N] [--start-frame N] [--shot image.ppm] [--realtime]\n"
#ifdef SG_EMBEDDED_ROM
         "Without a cartridge argument, starts the bundled game.\n"
#else
         "Without a cartridge, drop a .sg file into the window.\n"
#endif
         "Arrows: move. Space/Enter: button 1 (A/Start). Ctrl: button 2 (B). *: Select/Pause. Escape: quit.");
}
int main(int argc,char **argv){
    const char *rom_path=0,*shot=0;unsigned limit=0,start=~0u;int realtime=0;
    for(int i=1;i<argc;i++){
        if(!strcmp(argv[i],"--help")||!strcmp(argv[i],"-h")){usage();return 0;}
        else if(!strcmp(argv[i],"--realtime"))realtime=1;
        else if(!strcmp(argv[i],"--frames")&&i+1<argc)limit=strtoul(argv[++i],0,0);
        else if(!strcmp(argv[i],"--start-frame")&&i+1<argc)start=strtoul(argv[++i],0,0);
        else if(!strcmp(argv[i],"--shot")&&i+1<argc)shot=argv[++i];
        else if(argv[i][0]!='-'&&!rom_path)rom_path=argv[i];
        else{fprintf(stderr,"Unknown argument: %s\n",argv[i]);return 1;}
    }
    if(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_EVENTS|SDL_INIT_TIMER)){fprintf(stderr,"SDL: %s\n",SDL_GetError());return 1;}
    static const char title[]="SG-1000 — flèches, Espace/Ctrl, Entrée, *";
    PcFrontend pc={0};
    if(!pc_frontend_open(&pc,title,SG_WIDTH,SG_HEIGHT)){fprintf(stderr,"Display: %s\n",SDL_GetError());SDL_Quit();return 1;}
    pc.nominal_hz=3579545.0/59736.0;
    uint8_t *rom=0;char *dropped=0;int status=1;
    SDL_RWops *file=0;
#ifdef SG_EMBEDDED_ROM
    if(!rom_path)file=SDL_RWFromConstMem(sg_embedded_rom,sizeof(sg_embedded_rom));
#endif
    if(!rom_path&&!file){
        dropped=drop_cartridge(&pc);
        if(!dropped){status=0;goto cleanup;}
        rom_path=dropped;
    }
    SDL_SetWindowTitle(pc.window,title);
    /* SDL handles UTF-8 paths on Windows as well as Linux. */
    if(!file)file=SDL_RWFromFile(rom_path,"rb");
    if(!file){fprintf(stderr,"Cartridge: %s\n",SDL_GetError());goto cleanup;}
    Sint64 length=SDL_RWsize(file);
    if(length<=0||length>0xc000){SDL_RWclose(file);fprintf(stderr,"Unsupported cartridge size\n");goto cleanup;}
    size_t size=(size_t)length;rom=malloc(size);
    if(!rom||SDL_RWread(file,rom,1,size)!=size){SDL_RWclose(file);goto cleanup;}
    SDL_RWclose(file);
    device=pc_audio_open(22050);
    if(!device)fprintf(stderr,"Audio: %s\n",SDL_GetError());
    sg1000_init(rom,size,cart_ram);machine.ref_row=row;machine.frame=frame;sg1000_audio_rate(22050);
    static const PcButton layout[]={
        {SDL_SCANCODE_UP,SDL_CONTROLLER_BUTTON_DPAD_UP,1},{SDL_SCANCODE_DOWN,SDL_CONTROLLER_BUTTON_DPAD_DOWN,2},
        {SDL_SCANCODE_LEFT,SDL_CONTROLLER_BUTTON_DPAD_LEFT,4},{SDL_SCANCODE_RIGHT,SDL_CONTROLLER_BUTTON_DPAD_RIGHT,8},
        {SDL_SCANCODE_SPACE,SDL_CONTROLLER_BUTTON_A,16},{SDL_SCANCODE_LCTRL,SDL_CONTROLLER_BUTTON_B,32}};
    uint64_t frequency=SDL_GetPerformanceFrequency(),run_start=SDL_GetPerformanceCounter(),active_ticks=0;
    sg_input_t input={0};
    SDL_AddEventWatch(watch_keys,&input);
    while(!machine.cpu.fault&&(!limit||machine.frames<limit)){
        pc_frontend_poll(&pc,1);
        if(pc.quit)break;
        const Uint8 *keys=SDL_GetKeyboardState(0);
        uint8_t buttons=(uint8_t)(sg_input_buttons(keys)|pc_frontend_layout(&pc,layout,sizeof layout/sizeof *layout));
        if(machine.frames>=start&&machine.frames-start<10)buttons|=16;
        sg1000_buttons(0,buttons);sg1000_pause(sg_input_pause(&input,keys));
        uint64_t active_start=SDL_GetPerformanceCounter();
        machine.stop=0;sg1000_run();
        /* Capacity measures the core and sound queue, excluding presentation
         * and pacing. Current speed includes the entire real-time loop. */
        active_ticks+=SDL_GetPerformanceCounter()-active_start;
        if(!pc_frontend_present(&pc,pixels,SG_WIDTH,SG_HEIGHT,SG_WIDTH))break;
        if(!limit||realtime)pc_frontend_pace(&pc);
    }
    SDL_DelEventWatch(watch_keys,&input);
    uint64_t elapsed=SDL_GetPerformanceCounter()-run_start;
    printf("speed_current=%.1f%% speed_possible=%.1f%%\n",
        speed_percent(machine.frames,elapsed,frequency),speed_percent(machine.frames,active_ticks,frequency));
    status=machine.cpu.fault?1:0;
    if(shot&&!screenshot(shot)){perror(shot);status=1;}
    printf("frames=%u cycles=%u pc=%04x\n",machine.frames,machine.cyc,machine.cpu.pc);
cleanup:
    if(device)SDL_CloseAudioDevice(device);
    pc_frontend_close(&pc);
    SDL_free(dropped);SDL_Quit();free(rom);return status;
}
