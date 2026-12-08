ROOT = ..\..
!include "$(ROOT)\system.mak"

#######################/#######################################################
##
CFLAGS=-W4 -WX -Gy $(CFLAGS) -Zi -Fd$(BIND)\zstd.pdb -DDYNAMIC_BMI2=0 -DHUF_FORCE_DECOMPRESS_X1 \
       -DUNICODE -DZSTD_DISABLE_ASM -DZSTD_EXCLUDE_BTOPT_BLOCK_COMPRESSOR -DZSTD_EXCLUDE_BTULTRA_BLOCK_COMPRESSOR \
       -DZSTD_EXCLUDE_DFAST_BLOCK_COMPRESSOR -DZSTD_EXCLUDE_GREEDY_BLOCK_COMPRESSOR -DZSTD_EXCLUDE_LAZY2_BLOCK_COMPRESSOR \
       -DZSTD_EXCLUDE_LAZY_BLOCK_COMPRESSOR -DZSTD_FORCE_DECOMPRESS_SEQUENCES_SHORT -DZSTD_LEGACY_SUPPORT=0 -DZSTD_NO_INLINE \
       -DZSTD_STRIP_ERROR_STRINGS -DZSTD_TRACE=0
ZSTD_OBJDIR = $(OBJD)\libzstd
SRCDIR = .\lib

OBJS = \
    $(ZSTD_OBJDIR)\lib\common\debug.obj                         \
    $(ZSTD_OBJDIR)\lib\common\error_private.obj                 \
    $(ZSTD_OBJDIR)\lib\common\threading.obj                     \
    $(ZSTD_OBJDIR)\lib\common\pool.obj                          \
    $(ZSTD_OBJDIR)\lib\common\entropy_common.obj                \
    $(ZSTD_OBJDIR)\lib\common\fse_decompress.obj                \
    $(ZSTD_OBJDIR)\lib\common\xxhash.obj                        \
    $(ZSTD_OBJDIR)\lib\common\zstd_common.obj                   \
    $(ZSTD_OBJDIR)\lib\compress\fse_compress.obj                \
    $(ZSTD_OBJDIR)\lib\compress\hist.obj                        \
    $(ZSTD_OBJDIR)\lib\compress\huf_compress.obj                \
    $(ZSTD_OBJDIR)\lib\compress\zstd_compress_literals.obj      \
    $(ZSTD_OBJDIR)\lib\compress\zstd_double_fast.obj            \
    $(ZSTD_OBJDIR)\lib\compress\zstd_compress_sequences.obj     \
    $(ZSTD_OBJDIR)\lib\compress\zstd_compress_superblock.obj    \
    $(ZSTD_OBJDIR)\lib\compress\zstd_opt.obj                    \
    $(ZSTD_OBJDIR)\lib\compress\zstd_ldm.obj                    \
    $(ZSTD_OBJDIR)\lib\compress\zstd_fast.obj                   \
    $(ZSTD_OBJDIR)\lib\compress\zstd_preSplit.obj               \
    $(ZSTD_OBJDIR)\lib\compress\zstd_lazy.obj                   \
    $(ZSTD_OBJDIR)\lib\compress\zstdmt_compress.obj             \
    $(ZSTD_OBJDIR)\lib\compress\zstd_compress.obj               \
    $(ZSTD_OBJDIR)\lib\decompress\zstd_ddict.obj                \
    $(ZSTD_OBJDIR)\lib\decompress\huf_decompress.obj            \
    $(ZSTD_OBJDIR)\lib\decompress\zstd_decompress.obj           \
    $(ZSTD_OBJDIR)\lib\decompress\zstd_decompress_block.obj     \

##############################################################################
# --------------------------------
# Only our custom inference rules
# --------------------------------

.SUFFIXES:
.SUFFIXES: .c

{$(SRCDIR)\common}.c{$(ZSTD_OBJDIR)\lib\common}.obj:
    $(CC) $(CFLAGS) -I$(SRCDIR)  -Fo$@ -c $<

{$(SRCDIR)\compress}.c{$(ZSTD_OBJDIR)\lib\compress}.obj:
    $(CC) $(CFLAGS) -I$(SRCDIR)  -Fo$@ -c $<

{$(SRCDIR)\decompress}.c{$(ZSTD_OBJDIR)\lib\decompress}.obj:
    $(CC) $(CFLAGS) -I$(SRCDIR)  -Fo$@ -c $<

##############################################################################

all: dirs \
    $(BIND)\zstd.lib      \
    $(INCD)\zdict.h       \
    $(INCD)\zstd.h        \
    $(INCD)\zstd_errors.h \

##############################################################################

dirs:
    @if not exist "$(INCD)" mkdir "$(INCD)" && echo.   Created $(INCD)
    @if not exist "$(BIND)" mkdir "$(BIND)" && echo.   Created $(BIND)
    @if not exist "$(OBJD)" mkdir "$(OBJD)" && echo.   Created $(OBJD)
    @if not exist "$(ZSTD_OBJDIR)" mkdir "$(ZSTD_OBJDIR)" && echo.   Created $(ZSTD_OBJDIR)
    @if not exist "$(ZSTD_OBJDIR)\lib" mkdir "$(ZSTD_OBJDIR)\lib" && echo.   Created $(ZSTD_OBJDIR)\lib
    @if not exist "$(ZSTD_OBJDIR)\lib\common" mkdir "$(ZSTD_OBJDIR)\lib\common" && echo.   Created $(ZSTD_OBJDIR)\lib\common
    @if not exist "$(ZSTD_OBJDIR)\lib\compress" mkdir "$(ZSTD_OBJDIR)\lib\compress" && echo.   Created $(ZSTD_OBJDIR)\lib\compress
    @if not exist "$(ZSTD_OBJDIR)\lib\decompress" mkdir "$(ZSTD_OBJDIR)\lib\decompress" && echo.   Created $(ZSTD_OBJDIR)\lib\decompress

$(BIND)\zstd.lib : $(OBJS)
    $(AR) /out:$@ $(OBJS)

$(INCD)\zdict.h : $(SRCDIR)\zdict.h
    @copy $(SRCDIR)\zdict.h $@ /y

$(INCD)\zstd.h : $(SRCDIR)\zstd.h
    @copy $(SRCDIR)\zstd.h $@ /y

$(INCD)\zstd_errors.h : $(SRCDIR)\zstd_errors.h
    @copy $(SRCDIR)\zstd_errors.h $@ /y

$(ZSTD_OBJDIR)\lib\common\debug.obj : $(SRCDIR)\common\debug.c
$(ZSTD_OBJDIR)\lib\common\error_private.obj : $(SRCDIR)\common\error_private.c
$(ZSTD_OBJDIR)\lib\common\threading.obj : $(SRCDIR)\common\threading.c
$(ZSTD_OBJDIR)\lib\common\pool.obj : $(SRCDIR)\common\pool.c
$(ZSTD_OBJDIR)\lib\common\entropy_common.obj : $(SRCDIR)\common\entropy_common.c
$(ZSTD_OBJDIR)\lib\common\fse_decompress.obj : $(SRCDIR)\common\fse_decompress.c
$(ZSTD_OBJDIR)\lib\common\xxhash.obj : $(SRCDIR)\common\xxhash.c
$(ZSTD_OBJDIR)\lib\common\zstd_common.obj : $(SRCDIR)\common\zstd_common.c
$(ZSTD_OBJDIR)\lib\compress\fse_compress.obj : $(SRCDIR)\compress\fse_compress.c
$(ZSTD_OBJDIR)\lib\compress\hist.obj : $(SRCDIR)\compress\hist.c
$(ZSTD_OBJDIR)\lib\compress\huf_compress.obj : $(SRCDIR)\compress\huf_compress.c
$(ZSTD_OBJDIR)\lib\compress\zstd_compress_literals.obj : $(SRCDIR)\compress\zstd_compress_literals.c
$(ZSTD_OBJDIR)\lib\compress\zstd_double_fast.obj : $(SRCDIR)\compress\zstd_double_fast.c
$(ZSTD_OBJDIR)\lib\compress\zstd_compress_sequences.obj : $(SRCDIR)\compress\zstd_compress_sequences.c
$(ZSTD_OBJDIR)\lib\compress\zstd_compress_superblock.obj : $(SRCDIR)\compress\zstd_compress_superblock.c
$(ZSTD_OBJDIR)\lib\compress\zstd_opt.obj : $(SRCDIR)\compress\zstd_opt.c
$(ZSTD_OBJDIR)\lib\compress\zstd_ldm.obj : $(SRCDIR)\compress\zstd_ldm.c
$(ZSTD_OBJDIR)\lib\compress\zstd_fast.obj : $(SRCDIR)\compress\zstd_fast.c
$(ZSTD_OBJDIR)\lib\compress\zstd_preSplit.obj : $(SRCDIR)\compress\zstd_preSplit.c
$(ZSTD_OBJDIR)\lib\compress\zstd_lazy.obj : $(SRCDIR)\compress\zstd_lazy.c
$(ZSTD_OBJDIR)\lib\compress\zstdmt_compress.obj : $(SRCDIR)\compress\zstdmt_compress.c
$(ZSTD_OBJDIR)\lib\compress\zstd_compress.obj : $(SRCDIR)\compress\zstd_compress.c
$(ZSTD_OBJDIR)\lib\decompress\zstd_ddict.obj : $(SRCDIR)\decompress\zstd_ddict.c
$(ZSTD_OBJDIR)\lib\decompress\huf_decompress.obj : $(SRCDIR)\decompress\huf_decompress.c
$(ZSTD_OBJDIR)\lib\decompress\zstd_decompress.obj : $(SRCDIR)\decompress\zstd_decompress.c
$(ZSTD_OBJDIR)\lib\decompress\zstd_decompress_block.obj : $(SRCDIR)\decompress\zstd_decompress_block.c


##############################################################################

clean:
    -@del /q /s $(OBJS) $(BIND)\zstd.lib $(BIND)\zstd.pdb 2>nul
    -@del /q $(INCD)\zdict.h $(INCD)\zstd.h $(INCD)\zstd_errors.h 2>nul
    -@rd  /s /q "$(ZSTD_OBJDIR)" 2>nul

################################################################# End of File.
