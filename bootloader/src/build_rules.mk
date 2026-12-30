# Extra rules loaded into the bootloader's ASF child Makefile (via -f) by bootloader/src/Makefile.
#
# The ASF Makefile creates its object directories (src, hal/src, hpl/pm, ...) with its `$(SUB_DIRS)` rule, but no object
# waits for it, so under -j a file can be compiled before its directory exists. Order-only (after the |), so a
# directory's timestamp changing never forces a rebuild.
$(OBJS): | $(SUB_DIRS)
