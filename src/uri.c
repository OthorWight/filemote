#include "uri.h"

#include <string.h>

static gboolean credential_key(const char *key, gsize length)
{
    static const char *const names[] = {
        "password", "passwd", "pass", "pwd", "auth", "authorization", "bearer",
        "token", "secret", "signature", "sig", "credential", "credentials",
        "key", "apikey", "api_key", "accesskey", "access_key", "accesstoken",
        "session", "sessionid", "session_id", "sas", "awsaccesskeyid", NULL
    };
    g_autofree char *name = g_ascii_strdown(key, length);
    g_strdelimit(name, "-", '_');
    return g_strv_contains(names, name) || g_str_has_suffix(name, "_token") ||
           g_str_has_suffix(name, "_secret") || g_str_has_suffix(name, "_password") ||
           g_str_has_suffix(name, "_signature") || g_str_has_suffix(name, "_credential");
}

/* GUri has decoded unreserved characters in parameter names. Keep values
 * encoded so an escaped separator never becomes another parameter. */
static char *filter_parameters(const char *part)
{
    if (!part || !strchr(part, '='))
        return g_strdup(part);
    g_autoptr(GString) kept = g_string_new(NULL);
    for (const char *p = part; *p;) {
        const char *end = p + strcspn(p, "&;");
        const char *equal = memchr(p, '=', end - p);
        if (!equal || !credential_key(p, equal - p)) {
            if (kept->len)
                g_string_append_c(kept, p[-1]);
            g_string_append_len(kept, p, end - p);
        }
        p = *end ? end + 1 : end;
    }
    return kept->len ? g_string_free(g_steal_pointer(&kept), FALSE) : NULL;
}

char *fm_uri_without_credentials(const char *uri)
{
    if (!uri || !g_uri_peek_scheme(uri))
        return NULL;
    if (!strpbrk(uri, "@?#"))
        return g_strdup(uri);

    GUriFlags flags = G_URI_FLAGS_ENCODED | G_URI_FLAGS_PARSE_RELAXED |
                      G_URI_FLAGS_HAS_PASSWORD | G_URI_FLAGS_HAS_AUTH_PARAMS;
    g_autoptr(GUri) parsed = g_uri_parse(uri, flags, NULL);
    if (!parsed)
        return NULL;

    /* SMB uses DOMAIN;user before the password delimiter. */
    const char *params = g_uri_get_auth_params(parsed);
    if (g_str_equal(g_uri_get_scheme(parsed), "smb") && params && !g_uri_get_password(parsed) &&
        !strpbrk(params, "=;")) {
        g_clear_pointer(&parsed, g_uri_unref);
        parsed = g_uri_parse(uri, flags & ~G_URI_FLAGS_HAS_AUTH_PARAMS, NULL);
        if (!parsed)
            return NULL;
    }

    g_autofree char *query = filter_parameters(g_uri_get_query(parsed));
    g_autofree char *fragment = filter_parameters(g_uri_get_fragment(parsed));
    if (!g_uri_get_password(parsed) && !g_uri_get_auth_params(parsed) &&
        !g_strcmp0(query, g_uri_get_query(parsed)) && !g_strcmp0(fragment, g_uri_get_fragment(parsed)))
        return g_strdup(uri);

    GUriHideFlags hide = G_URI_HIDE_PASSWORD | G_URI_HIDE_AUTH_PARAMS | G_URI_HIDE_QUERY | G_URI_HIDE_FRAGMENT;
    if (g_uri_get_user(parsed) && !*g_uri_get_user(parsed))
        hide |= G_URI_HIDE_USERINFO;
    g_autofree char *base = g_uri_to_string_partial(parsed, hide);
    return g_strconcat(base, query ? "?" : "", query ? query : "",
                       fragment ? "#" : "", fragment ? fragment : "", NULL);
}

char *fm_file_uri(GFile *file)
{
    g_autofree char *uri = g_file_get_uri(file);
    return g_file_is_native(file) ? g_steal_pointer(&uri) : fm_uri_without_credentials(uri);
}

char *fm_display_path(GFile *file)
{
    if (g_file_is_native(file))
        return g_file_get_parse_name(file);
    char *uri = fm_file_uri(file);
    return uri ? uri : g_strdup("Remote location");
}
