# Extra rules loaded into the ASF child Makefile (via -f) by src/Makefile.
#
# The ASF Makefile's `%.o: %.c` rule can only place an object next to its
# source, so this rule maps $(SRC_DIR)/foo/bar.c -> $(BUILD_DIR)/foo/bar.o
# instead, keeping build artifacts out of src.
#
# Keep the compiler invocation in sync with the `%.o: %.c` rule in ASF/gcc/Makefile.

# The ASF Makefile creates the ASF object directories (hal/src, hpl/pm, ...) with its `$(SUB_DIRS)` rule, but no object
# waits for it, so under -j an ASF file can be compiled before its directory exists. Order-only (after the |), so a
# directory's timestamp changing never forces a rebuild.
$(OBJS): | $(SUB_DIRS)

# Each src object's FILE_ID for error codes (scripts/file_ids.py); objects rebuild when the IDs shift
-include $(FILE_IDS_MK)
$(filter $(BUILD_DIR)/%,$(OBJS)): $(FILE_IDS_MK)

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c
	@$(MK_DIR) "$(@D)"
	@echo Building file: $<
	@echo ARM/GNU C Compiler
	$(QUOTE)arm-none-eabi-gcc$(QUOTE) -x c -mthumb $(CFLAGS) -D__FILENAME__=\"$(notdir $<)\" $(if $(FILE_ID),-D__FILE_ID__=$(FILE_ID)) -Os -ffunction-sections -mlong-calls -g3 -Wall -c -std=gnu99 \
-D__SAMD51P20A__ -mcpu=cortex-m4 -mfloat-abi=hard -mfpu=fpv4-sp-d16 \
$(DIR_INCLUDES) \
-MD -MP -MF "$(@:%.o=%.d)" -MT"$(@:%.o=%.d)" -MT"$@" -o "$@" "$<"
	@echo Finished building: $<
