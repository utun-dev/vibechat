/* Файловые операции кэша вложений с UTF-8 путём длиннее Windows MAX_PATH. */
#include "test_utils.h"
#include "../lib/debug_config.h"
#include "../lib/file_io.h"
#include "../src/media_async/media_async.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void remove_directory(const char *path) {
#ifdef _WIN32
    wchar_t wide[FILE_IO_PATH_MAX];
    assert(!file_io_wide(path, wide));
    assert(RemoveDirectoryW(wide));
#else
    assert(!test_rmdir(path));
#endif
}

static void check_cache_entry(void *arg, const char *path, int64_t size) {
    assert(size == 3 && (strstr(path, "/first.blk") || strstr(path, "/video.mp4")));
    ++*(int*)arg;
}

int main(void) {
    debug_config_init();
    debug_set_category_level(DEBUG_CATEGORY_SYS, DEBUG_LEVEL_TRACE);
    char root[512] = "/tmp/utun-file-io-XXXXXX";
    assert(!test_mkdtemp(root));
    char component[151]; memset(component, 'a', 150); component[150] = 0;
    char first[704], second[896], block[944], published[944];
    snprintf(first, sizeof(first), "%s/%s", root, component);
    snprintf(second, sizeof(second), "%s/%s-\xd0\xb2\xd0\xb8\xd0\xb4\xd0\xb5\xd0\xbe", first, component);
    snprintf(block, sizeof(block), "%s/first.blk", second);
    snprintf(published, sizeof(published), "%s/video.mp4", second);
    printf("Checking cache paths: parent=%u bytes block=%u bytes\n", (unsigned)strlen(second), (unsigned)strlen(block));
    assert(strlen(second) > 260);
#ifdef _WIN32
    wchar_t wide[FILE_IO_PATH_MAX];
    assert(!file_io_wide(block, wide) && !wcsncmp(wide, L"\\\\?\\", 4) && !wcschr(wide, L'/'));
    char unc[512]; snprintf(unc, sizeof(unc), "//server/share/%s/../%s/%s/file", component, component, component);
    assert(!file_io_wide(unc, wide) && !wcsncmp(wide, L"\\\\?\\UNC\\server\\share\\", 21) && !wcsstr(wide, L"\\..\\"));
#endif
    assert(!file_io_mkdir_parents(block, 0700));
    assert(!file_io_mkdir_parents(block, 0700)); // Повторная загрузка переиспользует каталоги.
    assert(!file_io_ensure_regular(block));
    assert(!file_io_ensure_regular(block));
    FILE *file = file_io_open_update(block);
    assert(file && fwrite("abcd", 1, 4, file) == 4 && !fclose(file));
    assert(!file_io_resize(block, 3));
    assert(!file_io_sync_file(block));

    struct file_io_temp output = {0};
    assert(!file_io_temp_open(&output, published, FILE_IO_DURABLE));
    assert(fwrite("abc", 1, 3, output.file) == 3 && !file_io_temp_finish(&output));
    assert(!file_io_remove_orphan(output.temporary));
    assert(!file_io_temp_publish(&output, block, published));
    file_io_temp_discard(&output);
    file = file_io_open_read(published);
    char data[4] = {0};
    assert(file && fread(data, 1, sizeof(data), file) == 3 && !memcmp(data, "abc", 3) && !fclose(file));
    int files = 0;
    assert(!ma_dir_walk(first, check_cache_entry, &files) && files == 2);
    assert(file_io_remove_orphan(block) == 1 && file_io_remove_orphan(published) == 1);
    remove_directory(second); remove_directory(first); remove_directory(root);
    puts("Long cache path: create, read, write, publish and cleanup OK");
    return 0;
}
