#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../http_bench.h"
#ifndef PORT
#define PORT 80
#endif
#define MAX_EVENTS 1024
#define NUM_THREADS 4 // 根据 CPU 核心数调整

static _Atomic unsigned long long total_requests = 0;

void *stats_thread(void *arg) {
  (void)arg;
  unsigned long long last_requests = 0;
  while (1) {
    sleep(1);
    unsigned long long current_requests = total_requests;
    printf("[STATS] Total Requests: %llu, QPS: %llu\n", current_requests,
           current_requests - last_requests);
    last_requests = current_requests;
  }
  return NULL;
}

void set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

struct client {
  int fd;
  struct http_stream stream;
};

static int process_client(struct client *c) {
  struct http_stream *s = &c->stream;
  if (!s->pending) {
    char buf[4096];
    ssize_t n = recv(c->fd, buf, sizeof(buf), 0);
    if (n < 0 && (errno == EINTR || errno == EAGAIN))
      return 0;
    if (n <= 0 || consume_headers(s, buf, n) < 0)
      return -1;
  }
  while (s->pending) {
    ssize_t n = send(c->fd, response + s->sent, response_len - s->sent,
                     MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN)
      return 0;
    if (n <= 0)
      return -1;
    if (advance_response(s, n))
      ++total_requests;
  }
  return 0;
}

void *worker_thread(void *arg) {
  int thread_id = *(int *)arg;

  // 每个线程创建自己的 socket (SO_REUSEPORT)
  int server_fd = socket(AF_INET, SOCK_STREAM, 0);
  int opt = 1;
  setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));

  struct sockaddr_in address;
  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = INADDR_ANY;
  address.sin_port = htons(PORT);

  if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
    perror("bind failed");
    return NULL;
  }
  listen(server_fd, 4096);
  set_nonblock(server_fd);

  // 每个线程有自己的 epoll
  int epoll_fd = epoll_create1(0);
  struct epoll_event ev, events[MAX_EVENTS];
  ev.events = EPOLLIN;
  ev.data.ptr = NULL;
  epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server_fd, &ev);

  printf("Worker %d started on port %d\n", thread_id, PORT);

  while (1) {
    int n = epoll_wait(epoll_fd, events, MAX_EVENTS, -1);
    for (int i = 0; i < n; i++) {
      struct client *c = events[i].data.ptr;
      if (!c) {
        for (;;) {
          int fd = accept4(server_fd, NULL, NULL, SOCK_NONBLOCK);
          if (fd < 0)
            break;
          c = calloc(1, sizeof(*c));
          if (c) {
            c->fd = fd;
            ev.events = EPOLLIN;
            ev.data.ptr = c;
            if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev) == 0)
              continue;
            free(c);
          }
          close(fd);
        }
      } else {
        ev.data.ptr = c;
        int rc = process_client(c);
        ev.events = c->stream.pending ? EPOLLOUT : EPOLLIN;
        if (rc < 0 || epoll_ctl(epoll_fd, EPOLL_CTL_MOD, c->fd, &ev) < 0) {
          close(c->fd);
          free(c);
        }
      }
    }
  }
  return NULL;
}

int main() {
  pthread_t threads[NUM_THREADS];
  pthread_t stats_tid;
  int thread_ids[NUM_THREADS];

  // 启动统计线程
  pthread_create(&stats_tid, NULL, stats_thread, NULL);

  for (int i = 0; i < NUM_THREADS; i++) {
    thread_ids[i] = i;
    pthread_create(&threads[i], NULL, worker_thread, &thread_ids[i]);
  }

  printf("Multi-threaded server running with %d workers on port %d\n",
         NUM_THREADS, PORT);

  for (int i = 0; i < NUM_THREADS; i++) {
    pthread_join(threads[i], NULL);
  }
  return 0;
}
