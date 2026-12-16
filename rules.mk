# =============================================================================
# Общие правила сборки
# =============================================================================

# Правило для компиляции ассемблерных файлов
$(BUILD_DIR)/%.asm.o: %.asm
	@mkdir -p  $(dir $@)
	@echo "AS   $<"
	 $(AS) $(ASMFLAGS) -I. -M -MF $(@:.o=.d) -MT $@ -MP $<
	 $(AS) $(ASMFLAGS) -I. $< -o $@

# *_fpu.c собираются с FPU и SSE, остальное ядро без них
$(BUILD_DIR)/%_fpu.c.o: BASE_CFLAGS := $(filter-out -mgeneral-regs-only,$(BASE_CFLAGS))

# Правило для компиляции C файлов
$(BUILD_DIR)/%.c.o: %.c
	@mkdir -p  $(dir $@)
	@echo "CC   $<"
	 $(CC) $(BASE_CFLAGS)  $(EXTRA_CFLAGS) -c $< -o $@

# Автоматическая генерация зависимостей
$(BUILD_DIR)/%.c.d: %.c
	@mkdir -p  $(dir $@)
	 $(CC) $(BASE_CFLAGS) -MM -MT  $(@:.d=.o) $< > $@

# Правило для линковки ядра
 $(BUILD_KERNEL): $(OBJECTS) arch/x86_64/boot/link.ld
	@mkdir -p  $(dir $@)
	@echo "LD   $@"
	 $(LD) $(LDFLAGS) -o  $@ $(OBJECTS)
	@mkdir -p $(BOOT_DIR)
	@cp  $@ $(BOOT_DIR)/
	@echo "Kernel built successfully: $@"