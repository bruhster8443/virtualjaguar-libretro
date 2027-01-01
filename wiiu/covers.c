#include "covers.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_MAX_DIMENSIONS 4096
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_image.h"

#define MAX_FILE    (4 * 1024 * 1024)
#define NET_SECONDS 8                 /* without any progress */
#define SETTLE_MS   350               /* before bothering the server */
#define RETRY_MS    60000             /* after it could not be reached */

const char *covers_server = "thumbnails.libretro.com";
int covers_port = 80;

typedef struct
{
   int  game, has_art;
   char file[256], art[128];
} request_t;

static SDL_Thread *thread;
static SDL_mutex *lock;
static SDL_sem *work;
static SDL_atomic_t stopping, paused;
static char folder[512];
static int box_w, box_h;
static request_t wanted;              /* under lock, like the next two */
static unsigned wanted_serial;
static cover_t done;
static int done_ready;
static Uint32 offline_until;          /* the thread's own */
static int offline;

static int given_up(unsigned serial)
{
   int changed;
   if (SDL_AtomicGet(&stopping))
      return 1;
   SDL_LockMutex(lock);
   changed = serial != wanted_serial;
   SDL_UnlockMutex(lock);
   return changed;
}

/* ---- files -------------------------------------------------------------- */

static unsigned char *read_file(const char *path, int *size)
{
   FILE *f = fopen(path, "rb");
   unsigned char *data = NULL;
   long n;

   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   n = ftell(f);
   rewind(f);
   if (n > 0 && n <= MAX_FILE && (data = malloc(n))
       && fread(data, 1, n, f) != (size_t)n)
   {
      free(data);
      data = NULL;
   }
   fclose(f);
   *size = (int)n;
   return data;
}

static void write_file(const char *path, const unsigned char *data, int size)
{
   char part[820];
   FILE *f;
   int ok;

   snprintf(part, sizeof(part), "%s.part", path);
   if (!(f = fopen(part, "wb")))
      return;
   ok = fwrite(data, 1, size, f) == (size_t)size;
   ok = fclose(f) == 0 && ok;
   if (!ok || rename(part, path) != 0)
      remove(part);
}

/* ---- network ------------------------------------------------------------ */

/* Waits until the socket can be used, in short steps. */
static int ready(int s, int writing, unsigned serial)
{
   int step;
   for (step = 0; step < NET_SECONDS * 4 && !given_up(serial); step++)
   {
      struct timeval t = { 0, 250000 };
      fd_set set;
      int n;
      FD_ZERO(&set);
      FD_SET(s, &set);
      n = select(s + 1, writing ? NULL : &set, writing ? &set : NULL, NULL, &t);
      if (n > 0)
         return 1;
      if (n < 0)
         return 0;
   }
   return 0;
}

static int open_connection(unsigned serial)
{
   struct hostent *host = gethostbyname(covers_server);
   struct sockaddr_in to;
   int s, error = 0;
   socklen_t length = sizeof(error);

   if (!host || !host->h_addr_list || !host->h_addr_list[0])
      return -1;
   memset(&to, 0, sizeof(to));
   to.sin_family = AF_INET;
   to.sin_port   = htons((unsigned short)covers_port);
   memcpy(&to.sin_addr, host->h_addr_list[0], sizeof(to.sin_addr));
   if ((s = socket(AF_INET, SOCK_STREAM, 0)) < 0)
      return -1;
   fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
   if (connect(s, (struct sockaddr *)&to, sizeof(to)) != 0
       && (!ready(s, 1, serial)
           || getsockopt(s, SOL_SOCKET, SO_ERROR, &error, &length) != 0
           || error))
   {
      close(s);
      return -1;
   }
   return s;
}

/* The server's reply, headers and all, or NULL. */
static unsigned char *fetch(const char *path, int *size, unsigned serial)
{
   char ask[900];
   unsigned char *data = NULL;
   int s = open_connection(serial), sent = 0, length, used = 0, room = 0;

   if (s < 0)
      return NULL;
   length = snprintf(ask, sizeof(ask), "GET %s HTTP/1.0\r\nHost: %s\r\n"
         "User-Agent: VirtualJaguarU\r\nConnection: close\r\n\r\n", path,
         covers_server);
   while (sent < length && ready(s, 1, serial))
   {
      int n = (int)send(s, ask + sent, length - sent, 0);
      if (n <= 0)
         break;
      sent += n;
   }
   while (sent == length)
   {
      int n;
      if (room - used < 16384)
      {
         unsigned char *more;
         room = room ? room * 2 : 262144;
         if (room > MAX_FILE * 2 || !(more = realloc(data, room)))
            break;
         data = more;
      }
      if (!ready(s, 0, serial))
         break;
      n = (int)recv(s, data + used, room - used, 0);
      if (n == 0)
      {
         close(s);
         *size = used;
         return data;
      }
      if (n < 0)
         break;
      used += n;
   }
   close(s);
   free(data);
   return NULL;
}

/* Downloads a picture.  status: its HTTP status, 0 if there was no answer. */
static unsigned char *download(const char *art, int *size, int *status,
      unsigned serial)
{
   char path[700];
   unsigned char *reply;
   int used, total, i, n;
   long expected = -1;

   *status = 0;
   n = snprintf(path, sizeof(path), "/Atari%%20-%%20Jaguar/Named_Boxarts/");
   for (i = 0; art[i] && n < (int)sizeof(path) - 8; i++)
   {
      unsigned char c = (unsigned char)art[i];
      if (strchr("&*/:`<>?\\|\"", c))
         c = '_';                     /* as the server names its files */
      n += snprintf(path + n, sizeof(path) - n,
            isalnum(c) || strchr("-_.()!,", c) ? "%c" : "%%%02X", c);
   }
   snprintf(path + n, sizeof(path) - n, ".png");

   if (!(reply = fetch(path, &total, serial)))
      return NULL;
   for (used = 0; used + 4 <= total && memcmp(reply + used, "\r\n\r\n", 4); )
      used++;
   if (used + 4 > total || total < 16 || memcmp(reply, "HTTP/", 5))
   {
      free(reply);
      return NULL;
   }
   reply[used] = '\0';
   *status = atoi((char *)reply + 9);
   for (i = 0; i < used; i++)
      if (reply[i] == '\n'
          && !strncasecmp((char *)reply + i + 1, "Content-Length:", 15))
         expected = atol((char *)reply + i + 16);
   total -= used + 4;
   if (*status != 200 || total <= 0 || (expected >= 0 && expected != total))
   {
      free(reply);
      return NULL;
   }
   memmove(reply, reply + used + 4, total);
   *size = total;
   return reply;
}

/* ---- pictures ----------------------------------------------------------- */

/* Decodes and shrinks to fit, averaging the pixels that fall together. */
static int make_cover(cover_t *out, const unsigned char *data, int size)
{
   int w, h, n, x, y, ow, oh;
   unsigned char *rgba;

   if (!stbi_info_from_memory(data, size, &w, &h, &n) || w < 1 || h < 1
       || (long)w * h > 3000000)
      return 0;
   if (!(rgba = stbi_load_from_memory(data, size, &w, &h, &n, 4)))
      return 0;
   ow = box_w;
   oh = h * box_w / w;
   if (oh > box_h)
   {
      oh = box_h;
      ow = w * box_h / h;
   }
   ow = ow < 1 ? 1 : ow;
   oh = oh < 1 ? 1 : oh;
   if (!(out->pixels = malloc((size_t)ow * oh * 4)))
   {
      stbi_image_free(rgba);
      return 0;
   }
   for (y = 0; y < oh; y++)
      for (x = 0; x < ow; x++)
      {
         int x0 = x * w / ow, x1 = (x + 1) * w / ow;
         int y0 = y * h / oh, y1 = (y + 1) * h / oh, i, j, count;
         unsigned sum[3] = { 0, 0, 0 };
         x1 = x1 > x0 ? x1 : x0 + 1;
         y1 = y1 > y0 ? y1 : y0 + 1;
         for (j = y0; j < y1; j++)
            for (i = x0; i < x1; i++)
            {
               const unsigned char *p = rgba + ((size_t)j * w + i) * 4;
               sum[0] += p[0];
               sum[1] += p[1];
               sum[2] += p[2];
            }
         count = (x1 - x0) * (y1 - y0);
         out->pixels[y * ow + x] = 0xFF000000u | (sum[0] / count) << 16
                                 | (sum[1] / count) << 8 | (sum[2] / count);
      }
   stbi_image_free(rgba);
   out->w = ow;
   out->h = oh;
   return 1;
}

static int from_folder(cover_t *out, const char *name)
{
   static const char *const ext[] = { "png", "jpg", "jpeg" };
   size_t i;
   for (i = 0; i < 3; i++)
   {
      char path[800];
      int size, ok;
      unsigned char *data;
      snprintf(path, sizeof(path), "%s/%s.%s", folder, name, ext[i]);
      if (!(data = read_file(path, &size)))
         continue;
      ok = make_cover(out, data, size);
      free(data);
      if (ok)
         return 1;
      snprintf(out->note, sizeof(out->note), "could not read cover %.60s.%s",
               name, ext[i]);
   }
   return 0;
}

static void find_cover(const request_t *r, cover_t *out, unsigned serial)
{
   unsigned char *data;
   int size, status, waited;

   if (from_folder(out, r->file) || out->note[0]
       || (r->has_art && from_folder(out, r->art)) || !r->has_art)
      return;
   if (offline && !SDL_TICKS_PASSED(SDL_GetTicks(), offline_until))
      return;
   /* Someone scrolling past is not asking for a download. */
   for (waited = 0; waited < SETTLE_MS; waited += 50)
   {
      if (given_up(serial))
         return;
      SDL_Delay(50);
   }
   data = download(r->art, &size, &status, serial);
   if (given_up(serial))
   {
      free(data);
      return;
   }
   offline = status == 0;
   if (offline)
      offline_until = SDL_GetTicks() + RETRY_MS;
   if (data && make_cover(out, data, size))
   {
      char path[800];
      snprintf(path, sizeof(path), "%s/%s.png", folder, r->file);
      write_file(path, data, size);
      snprintf(out->note, sizeof(out->note), "downloaded cover (%d KB)",
               size / 1024);
   }
   else if (offline)
      snprintf(out->note, sizeof(out->note), "cover server not reached");
   else
      snprintf(out->note, sizeof(out->note), "no usable cover, status %d",
               status);
   free(data);
}

static int cover_thread(void *unused)
{
   unsigned finished = 0;
   (void)unused;
   SDL_SetThreadPriority(SDL_THREAD_PRIORITY_LOW);
   while (!SDL_AtomicGet(&stopping))
   {
      request_t r;
      cover_t out;
      unsigned serial;

      SDL_SemWait(work);
      SDL_LockMutex(lock);
      r = wanted;
      serial = wanted_serial;
      SDL_UnlockMutex(lock);
      if (serial == finished || SDL_AtomicGet(&stopping)
          || SDL_AtomicGet(&paused))
         continue;
      memset(&out, 0, sizeof(out));
      out.game = r.game;
      find_cover(&r, &out, serial);
      SDL_LockMutex(lock);
      if (serial == wanted_serial)
      {
         if (done_ready)
            free(done.pixels);
         done = out;
         done_ready = 1;
         finished = serial;
      }
      else
         free(out.pixels);
      SDL_UnlockMutex(lock);
   }
   return 0;
}

/* ---- the menu's side ---------------------------------------------------- */

void covers_start(const char *path, int max_w, int max_h)
{
   snprintf(folder, sizeof(folder), "%s", path);
   box_w = max_w;
   box_h = max_h;
   SDL_AtomicSet(&stopping, 0);
   SDL_AtomicSet(&paused, 0);
   lock = SDL_CreateMutex();
   work = SDL_CreateSemaphore(0);
   if (lock && work)
      thread = SDL_CreateThreadWithStackSize(cover_thread, "vj covers",
            128 * 1024, NULL);
}

void covers_stop(void)
{
   if (!thread)
      return;
   SDL_AtomicSet(&stopping, 1);
   SDL_SemPost(work);
   SDL_WaitThread(thread, NULL);
   thread = NULL;
   if (done_ready)
      free(done.pixels);
   done_ready = 0;
   SDL_DestroySemaphore(work);
   SDL_DestroyMutex(lock);
}

void covers_want(int game, const char *file_name, const char *art_name)
{
   const char *dot = strrchr(file_name, '.');
   if (!thread)
      return;
   SDL_LockMutex(lock);
   wanted.game = game;
   snprintf(wanted.file, sizeof(wanted.file), "%.*s",
            (int)(dot ? dot - file_name : (int)strlen(file_name)), file_name);
   wanted.has_art = art_name != NULL;
   snprintf(wanted.art, sizeof(wanted.art), "%s", art_name ? art_name : "");
   wanted_serial++;
   SDL_UnlockMutex(lock);
   SDL_SemPost(work);
}

int covers_poll(cover_t *out)
{
   int got;
   if (!thread)
      return 0;
   SDL_LockMutex(lock);
   got = done_ready;
   if (got)
      *out = done;
   done_ready = 0;
   SDL_UnlockMutex(lock);
   return got;
}

void covers_pause(int on)
{
   if (!thread)
      return;
   SDL_AtomicSet(&paused, on);
   SDL_LockMutex(lock);
   wanted_serial++;                   /* drops what it is doing */
   SDL_UnlockMutex(lock);
}
