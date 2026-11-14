ROOT=$(abspath $(CURDIR)/../..)
L=$(ROOT)/firmware/managed_components/lvgl__lvgl
F=$(ROOT)/firmware/main
IDF_PATH?=$(HOME)/esp/esp-idf
J=$(IDF_PATH)/components/json/cJSON
CFLAGS=-O1 -g0 -w -DLV_CONF_INCLUDE_SIMPLE -DART='"art.rgb565"' -Iinc -I$(L) -I$(F) -I$(J)
LVSRC=$(shell find $(L)/src -name '*.c')
APPSRC=$(F)/backlight.c $(F)/settings.c $(F)/ui.c $(F)/ui_bar.c $(F)/ui_settings.c $(F)/ui_controls.c $(F)/ui_clock.c $(F)/ui_stats.c $(F)/ui_weather.c $(F)/ui_bomb.c $(wildcard $(F)/fonts/*.c) $(J)/cJSON.c sim2.c
LVOBJ=$(patsubst $(L)/%.c,obj/lv/%.o,$(LVSRC))
sim2: $(LVOBJ) $(APPSRC) sweep.c $(F)/link.c $(F)/dash.h $(F)/ui_priv.h $(wildcard inc/*.h inc/*/*.h)
	gcc $(CFLAGS) -o sim2 $(APPSRC) $(LVOBJ) -lm -lz -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free
obj/lv/%.o: $(L)/%.c inc/lv_conf.h
	@mkdir -p $(dir $@)
	@gcc $(CFLAGS) -c $< -o $@

# Long-run memory model (soak.c): 32-bit, its own LVGL objects, internal RAM modelled by --wrap.
OBJ32=$(patsubst $(L)/%.c,obj32/lv/%.o,$(LVSRC))
SOAKSRC=$(F)/backlight.c $(F)/settings.c $(F)/ui.c $(F)/ui_bar.c $(F)/ui_settings.c $(F)/ui_controls.c $(F)/ui_clock.c $(F)/ui_stats.c $(F)/ui_weather.c $(F)/ui_bomb.c $(wildcard $(F)/fonts/*.c) $(J)/cJSON.c soak.c
soak: $(OBJ32) $(SOAKSRC) $(F)/link.c $(F)/dash.h $(F)/ui_priv.h $(wildcard inc/*.h inc/*/*.h soakinc/*.h)
	gcc -m32 -Isoakinc $(CFLAGS) -o soak $(SOAKSRC) $(OBJ32) -lm -lz -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free
obj32/lv/%.o: $(L)/%.c inc/lv_conf.h
	@mkdir -p $(dir $@)
	@gcc -m32 $(CFLAGS) -c $< -o $@
