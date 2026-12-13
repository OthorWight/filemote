#include "columns.h"

static void layout(void)
{
    g_autoptr(GKeyFile) config = g_key_file_new();
    g_key_file_set_value(config, "Columns", "Order", "size;unknown;size;name;");
    g_key_file_set_value(config, "Columns", "Visible", "owner;owner;missing;size;");
    FmColumnLayout columns;
    fm_columns_load(&columns, config);
    g_assert_cmpint(columns.order[0], ==, COL_SIZE);
    g_assert_cmpint(columns.order[1], ==, COL_NAME);
    for (guint i = 2; i < COL_COUNT; i++)
        g_assert_cmpint(columns.order[i], ==, i);
    guint visible = (1u << COL_OWNER) | (1u << COL_SIZE);
    g_assert_cmpuint(fm_columns_visible(&columns, TRUE), ==, visible);
    fm_columns_save(&columns, config);
    FmColumnLayout restored;
    fm_columns_load(&restored, config);
    g_assert_cmpuint(restored.visible, ==, visible);
    for (guint i = 0; i < COL_COUNT; i++)
        g_assert_cmpint(restored.order[i], ==, columns.order[i]);

    columns = fm_columns_default();
    fm_columns_save(&columns, config);
    fm_columns_load(&restored, config);
    g_assert_false(g_key_file_has_key(config, "Columns", "Visible", NULL));
    guint compact = (1u << COL_NAME) | (1u << COL_SIZE) | (1u << COL_MODIFIED);
    g_assert_cmpuint(fm_columns_visible(&restored, TRUE), ==, compact);
    g_assert_cmpuint(fm_columns_visible(&restored, FALSE), ==, compact | (1u << COL_TYPE));
}

static GFileInfo *entry(const char *name, GFileType type)
{
    GFileInfo *info = g_file_info_new();
    g_file_info_set_file_type(info, type);
    g_file_info_set_is_symlink(info, FALSE);
    g_file_info_set_content_type(info, "text/plain");
    g_file_info_set_name(info, name);
    g_file_info_set_display_name(info, name);
    fm_columns_index_file(info);
    return info;
}

static void before(Column column, GFileInfo *a, GFileInfo *b)
{
    g_test_message("Sorting by %s", fm_column_specs[column].title);
    g_assert_cmpint(fm_column_compare(a, b, GINT_TO_POINTER(column)), <, 0);
    g_assert_cmpint(fm_column_compare(b, a, GINT_TO_POINTER(column)), >, 0);
    g_assert_cmpint(fm_column_compare(a, a, GINT_TO_POINTER(column)), ==, 0);
}

static void sorting(void)
{
    g_autoptr(GFileInfo) a = entry("item2.TXT", G_FILE_TYPE_REGULAR);
    g_autoptr(GFileInfo) b = entry("Item10.txt", G_FILE_TYPE_REGULAR);
    g_autoptr(GFileInfo) folder = entry("folder.zip", G_FILE_TYPE_DIRECTORY);
    g_autoptr(GFileInfo) hidden = entry(".profile", G_FILE_TYPE_REGULAR);
    before(COL_NAME, a, b);
    before(COL_EXTENSION, folder, a);
    before(COL_EXTENSION, hidden, b);
    g_assert_cmpint(fm_column_compare(a, b, GINT_TO_POINTER(COL_EXTENSION)), ==, 0);

    g_file_info_set_size(a, 10);
    g_file_info_set_size(b, G_MAXINT64);
    before(COL_SIZE, a, b);
    g_file_info_set_attribute_uint64(b, G_FILE_ATTRIBUTE_UNIX_INODE, G_MAXUINT64);
    before(COL_INODE, a, b);
    g_file_info_set_attribute_uint64(a, G_FILE_ATTRIBUTE_TIME_MODIFIED, 100);
    before(COL_MODIFIED, b, a);
    g_file_info_set_attribute_uint64(b, G_FILE_ATTRIBUTE_TIME_MODIFIED, 100);
    g_file_info_set_attribute_uint32(b, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC, 1);
    before(COL_MODIFIED, a, b);
    g_file_info_set_attribute_uint64(a, G_FILE_ATTRIBUTE_TIME_CREATED, (guint64) -1);
    g_file_info_set_attribute_uint64(b, G_FILE_ATTRIBUTE_TIME_CREATED, 0);
    before(COL_CREATED, a, b);
    g_file_info_set_attribute_uint32(a, G_FILE_ATTRIBUTE_UNIX_MODE, 0100644);
    g_file_info_set_attribute_uint32(b, G_FILE_ATTRIBUTE_UNIX_MODE, 0040755);
    before(COL_PERMISSIONS, a, b);
}

static void metadata(void)
{
    g_autoptr(GFileInfo) file = entry("photo.raw.jpg", G_FILE_TYPE_REGULAR);
    g_file_info_remove_attribute(file, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
    for (Column c = COL_SIZE; c < COL_COUNT; c++) {
        if (c == COL_TYPE || c == COL_EXTENSION)
            continue;
        g_autofree char *text = fm_column_text(c, file, NULL);
        g_assert_null(text);
    }
    g_file_info_set_attribute_uint32(file, G_FILE_ATTRIBUTE_UNIX_UID, 123);
    g_file_info_set_attribute_uint32(file, G_FILE_ATTRIBUTE_UNIX_MODE, 07754);
    g_file_info_set_attribute_uint64(file, G_FILE_ATTRIBUTE_UNIX_INODE, G_MAXUINT64);
    g_autofree char *extension = fm_column_text(COL_EXTENSION, file, NULL);
    g_autofree char *owner = fm_column_text(COL_OWNER, file, NULL);
    g_autofree char *permissions = fm_column_text(COL_PERMISSIONS, file, NULL);
    g_autofree char *inode = fm_column_text(COL_INODE, file, NULL);
    g_assert_cmpstr(extension, ==, "jpg");
    g_assert_cmpstr(owner, ==, "123");
    g_assert_cmpstr(permissions, ==, "rwsr-sr-T");
    g_assert_cmpstr(inode, ==, "18446744073709551615");
    g_file_info_set_attribute_string(file, G_FILE_ATTRIBUTE_OWNER_USER, "owner");
    g_autofree char *named = fm_column_text(COL_OWNER, file, NULL);
    g_assert_cmpstr(named, ==, "owner");
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/columns/layout", layout);
    g_test_add_func("/columns/sorting", sorting);
    g_test_add_func("/columns/metadata", metadata);
    return g_test_run();
}
