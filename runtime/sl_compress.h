/* What sl_compress.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_compress.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_COMPRESS_H
#define SL_COMPRESS_H

SL_API long long sl_compress_crc32_update(long long crc, sl_bytes *in);
SL_API long long sl_compress_crc32(sl_bytes *in);
SL_API sl_res_bytes_str *sl_compress_gzip(sl_bytes *in);
SL_API sl_res_bytes_str *sl_compress_gzip_level(sl_bytes *in, long long level);
SL_API sl_res_bytes_str *sl_compress_deflate(sl_bytes *in);
SL_API sl_res_bytes_str *sl_compress_deflate_raw(sl_bytes *in);
SL_API sl_res_bytes_str *sl_compress_gunzip(sl_bytes *in, long long max_out);
SL_API sl_res_bytes_str *sl_compress_inflate(sl_bytes *in, long long max_out);
SL_API sl_res_bytes_str *sl_compress_inflate_raw(sl_bytes *in,
    long long max_out);
SL_API sl_res_bytes_str *sl_compress_deflate_raw_flush(sl_bytes *in);
SL_API sl_res_bytes_str *sl_compress_zstd_level(sl_bytes *in, long long level);
SL_API sl_res_bytes_str *sl_compress_zstd(sl_bytes *in);
SL_API sl_res_bytes_str *sl_compress_unzstd(sl_bytes *in, long long max_out);
SL_API sl_res_rawptr_str *sl_compress_zstd_writer(long long level);
SL_API sl_res_bytes_str *sl_compress_zstd_write(void *wv, sl_bytes *data);
SL_API sl_res_bytes_str *sl_compress_zstd_flush(void *wv);
SL_API sl_res_bytes_str *sl_compress_zstd_finish(void *wv);
SL_API sl_res_rawptr_str *sl_compress_zstd_reader(long long max_out);
SL_API sl_res_bytes_str *sl_compress_zstd_read(void *rv, sl_bytes *chunk);
SL_API void sl_compress_zstd_reader_close(void *rv);
SL_API sl_res_bytes_str *sl_compress_brotli_level(sl_bytes *in,
    long long level);
SL_API sl_res_bytes_str *sl_compress_brotli(sl_bytes *in);
SL_API sl_res_bytes_str *sl_compress_unbrotli(sl_bytes *in, long long max_out);
SL_API sl_res_rawptr_str *sl_compress_brotli_writer(long long level);
SL_API sl_res_bytes_str *sl_compress_brotli_write(void *wv, sl_bytes *data);
SL_API sl_res_bytes_str *sl_compress_brotli_flush(void *wv);
SL_API sl_res_bytes_str *sl_compress_brotli_finish(void *wv);
SL_API sl_res_rawptr_str *sl_compress_brotli_reader(long long max_out);
SL_API sl_res_bytes_str *sl_compress_brotli_read(void *rv, sl_bytes *chunk);
SL_API void sl_compress_brotli_reader_close(void *rv);
SL_API sl_res_bytes_str *sl_compress_lz4_level(sl_bytes *in, long long level);
SL_API sl_res_bytes_str *sl_compress_lz4(sl_bytes *in);
SL_API sl_res_bytes_str *sl_compress_unlz4(sl_bytes *in, long long max_out);
SL_API sl_res_rawptr_str *sl_compress_lz4_writer(long long level);
SL_API sl_res_bytes_str *sl_compress_lz4_write(void *wv, sl_bytes *data);
SL_API sl_res_bytes_str *sl_compress_lz4_flush(void *wv);
SL_API sl_res_bytes_str *sl_compress_lz4_finish(void *wv);
SL_API sl_res_rawptr_str *sl_compress_lz4_reader(long long max_out);
SL_API sl_res_bytes_str *sl_compress_lz4_read(void *rv, sl_bytes *chunk);
SL_API void sl_compress_lz4_reader_close(void *rv);

#endif
