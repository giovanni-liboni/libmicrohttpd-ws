/*
 * Copyright 2016-2026 Giovanni Liboni, part of libmicrohttpd-ws
 * SPDX-License-Identifier: LGPL-2.1-only
 *
 * Example: static files from a web root + a WebSocket echo server.
 *   main PORT [WWW_DIR]      (WWW_DIR defaults to ./example/www)
 */
#include <mhd_ws.h>

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_DOCUMENT "ws_echo.html"
#define NOT_FOUND_PAGE "<html><body>File not found</body></html>"

static char www_root[PATH_MAX];
static struct mhd_ws_server *ws;

static const struct { const char *ext; const char *mime; } mime_types[] = {
  { ".html", "text/html" }, { ".htm", "text/html" }, { ".css", "text/css" },
  { ".js", "text/javascript" }, { ".svg", "image/svg+xml" },
  { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" },
  { ".gif", "image/gif" }, { ".ico", "image/x-icon" }, { ".xml", "text/xml" },
};


static const char *
mime_type (const char *path)
{
  const char *dot = strrchr (path, '.');
  size_t i;

  for (i = 0; NULL != dot && i < sizeof (mime_types) / sizeof (mime_types[0]); i++)
    if (0 == strcmp (dot, mime_types[i].ext))
      return mime_types[i].mime;
  return "application/octet-stream";
}


static void
echo (void *cls, struct mhd_ws_conn *conn, void *req_cls, enum mhd_ws_type type,
      const void *data, size_t len)
{
  (void) cls;
  (void) req_cls;
  (void) mhd_ws_send (conn, type, data, len);
}


static enum MHD_Result
not_found (struct MHD_Connection *connection)
{
  struct MHD_Response *r =
    MHD_create_response_from_buffer_static (strlen (NOT_FOUND_PAGE), NOT_FOUND_PAGE);
  enum MHD_Result ret;

  if (NULL == r)
    return MHD_NO;
  MHD_add_response_header (r, MHD_HTTP_HEADER_CONTENT_TYPE, "text/html");
  ret = MHD_queue_response (connection, MHD_HTTP_NOT_FOUND, r);
  MHD_destroy_response (r);
  return ret;
}


/* Serve a file only if its resolved path stays inside www_root. */
static enum MHD_Result
serve_file (struct MHD_Connection *connection, const char *url)
{
  char wanted[PATH_MAX], resolved[PATH_MAX];
  size_t root_len = strlen (www_root);
  struct MHD_Response *r;
  struct stat st;
  enum MHD_Result ret;
  int fd, n;

  n = snprintf (wanted, sizeof (wanted), "%s%s%s", www_root, url,
                (0 == strcmp (url, "/")) ? DEFAULT_DOCUMENT : "");
  if ( (n < 0) || ((size_t) n >= sizeof (wanted)) ||
       (NULL == realpath (wanted, resolved)) ||
       (0 != strncmp (resolved, www_root, root_len)) ||
       ('/' != resolved[root_len]) )
    return not_found (connection);

  fd = open (resolved, O_RDONLY);
  if (-1 == fd)
    return not_found (connection);
  if ( (0 != fstat (fd, &st)) || (! S_ISREG (st.st_mode)) )
  {
    close (fd);
    return not_found (connection);
  }
  r = MHD_create_response_from_fd ((size_t) st.st_size, fd); /* MHD closes fd */
  if (NULL == r)
  {
    close (fd);
    return MHD_NO;
  }
  MHD_add_response_header (r, MHD_HTTP_HEADER_CONTENT_TYPE, mime_type (resolved));
  ret = MHD_queue_response (connection, MHD_HTTP_OK, r);
  MHD_destroy_response (r);
  return ret;
}


static enum MHD_Result
handle_request (void *cls, struct MHD_Connection *connection,
                const char *url, const char *method, const char *version,
                const char *upload_data, size_t *upload_data_size, void **req_cls)
{
  (void) cls; (void) version; (void) upload_data; (void) upload_data_size;
  (void) req_cls;

  if (mhd_ws_is_upgrade_request (connection, method))
    return mhd_ws_upgrade (ws, connection);
  if ( (0 != strcmp (method, MHD_HTTP_METHOD_GET)) &&
       (0 != strcmp (method, MHD_HTTP_METHOD_HEAD)) )
    return MHD_NO;
  return serve_file (connection, url);
}


int
main (int argc, char *const *argv)
{
  struct MHD_Daemon *daemon;

  if ( (argc < 2) || (argc > 3) )
  {
    fprintf (stderr, "usage: %s PORT [WWW_DIR]\n", argv[0]);
    return 1;
  }
  if (NULL == realpath ((3 == argc) ? argv[2] : "example/www", www_root))
  {
    perror ("web root");
    return 1;
  }
  ws = mhd_ws_server_create (&echo, NULL, NULL, NULL); /* default limits */
  if (NULL == ws)
    return 1;
  daemon = MHD_start_daemon (MHD_ALLOW_UPGRADE | MHD_USE_AUTO
                             | MHD_USE_INTERNAL_POLLING_THREAD
                             | MHD_USE_ERROR_LOG,
                             (uint16_t) atoi (argv[1]), NULL, NULL,
                             &handle_request, NULL, MHD_OPTION_END);
  if (NULL == daemon)
  {
    fprintf (stderr, "cannot start the daemon on port %s\n", argv[1]);
    mhd_ws_server_destroy (ws); /* no daemon ran: nothing can be in flight */
    return 1;
  }
  printf ("Serving %s on http://localhost:%s - press Enter to stop\n",
          www_root, argv[1]);
  (void) getc (stdin);

  mhd_ws_server_shutdown (ws); /* before MHD_stop_daemon */
  MHD_stop_daemon (daemon);
  mhd_ws_server_destroy (ws);  /* after it */
  return 0;
}
