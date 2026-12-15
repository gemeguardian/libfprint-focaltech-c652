// SPDX-License-Identifier: LGPL-2.1-or-later
#include <glib.h>
#include <glib/gstdio.h>
#include "private_io.h"

int main(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("focaltech-private-XXXXXX", NULL);
    g_assert_nonnull(dir);
    g_autofree gchar *file = g_build_filename(dir, "print.bin", NULL);
    g_autofree gchar *target = g_build_filename(dir, "target", NULL);
    g_autofree gchar *subdir = g_build_filename(dir, "gallery", NULL);
    struct stat st;
    mode_t old = umask(0);
    g_assert_cmpint(private_write_file(file, "first", 5), ==, 0);
    g_assert_cmpint(stat(file, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    g_assert_cmpint(chmod(file, 0644), ==, 0);
    g_assert_cmpint(private_write_file(file, "second", 6), ==, 0);
    g_assert_cmpint(stat(file, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    g_assert_cmpint(rename(file, target), ==, 0);
    g_assert_cmpint(symlink(target, file), ==, 0);
    g_assert_cmpint(private_write_file(file, "private", 7), ==, 0);
    g_assert_cmpint(lstat(file, &st), ==, 0);
    g_assert_true(S_ISREG(st.st_mode));
    g_autofree gchar *contents = NULL;
    g_assert_true(g_file_get_contents(target, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "second"); // Never follow an output symlink.
    g_assert_cmpint(private_mkdir(subdir), ==, 0);
    g_assert_cmpint(chmod(subdir, 0755), ==, 0);
    g_assert_cmpint(private_mkdir(subdir), ==, 0);
    g_assert_cmpint(stat(subdir, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
    g_assert_cmpint(private_write_file(subdir, "fail", 4), ==, -1);
    GDir *listing = g_dir_open(dir, 0, NULL);
    const char *entry;
    while ((entry = g_dir_read_name(listing))) g_assert_null(strstr(entry, ".tmp."));
    g_dir_close(listing);
    g_assert_cmpint(unlink(file), ==, 0);
    g_assert_cmpint(symlink(subdir, file), ==, 0);
    g_assert_cmpint(private_mkdir(file), ==, -1);
    umask(old);
    g_assert_cmpint(unlink(file), ==, 0);
    g_assert_cmpint(unlink(target), ==, 0);
    g_assert_cmpint(rmdir(subdir), ==, 0);
    g_assert_cmpint(rmdir(dir), ==, 0);
    puts("private exports: permissions, overwrite, symlinks and error cleanup passed");
}
