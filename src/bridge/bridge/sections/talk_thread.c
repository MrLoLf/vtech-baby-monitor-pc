static void *talk_thread_fn(void *arg) {
  talk_ctx_t *ctx = (talk_ctx_t *)arg;
  LOG("talk: thread START (ctrl=%s pcm=%s codec=%d rate=%d)", ctx->ctrl_fifo,
      ctx->pcm_fifo, ctx->codec, ctx->sample_rate);

  /* O_RDWR: the relay opens/writes/closes the fifo per command, so a
   * read-only fd sees EOF after the first command and the thread (with it
   * the whole bridge stream) dies. With O_RDWR this process is itself a
   * writer, so the fifo never reports EOF. */
  int cfd = open(ctx->ctrl_fifo, O_RDWR | O_NONBLOCK);
  if (cfd < 0) {
    LOG("talk: open ctrl fifo %s: %s", ctx->ctrl_fifo, strerror(errno));
    return NULL;
  }
  char cmd[64];
  size_t cmd_len = 0;
  int running = 0;
  while (!ctx->stop) {
    struct pollfd pfd = {cfd, POLLIN, 0};
    int pr = poll(&pfd, 1, 200);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (pr > 0) {
      ssize_t n = read(cfd, cmd + cmd_len, sizeof(cmd) - 1 - cmd_len);
      if (n > 0) {
        cmd_len += (size_t)n;
        cmd[cmd_len] = '\0';
        /* Process complete newline-terminated commands. */
        char *nl;
        while ((nl = strchr(cmd, '\n')) != NULL) {
          *nl = '\0';
          char *line = cmd;
          while (*line == ' ' || *line == '\r' || *line == '\t')
            line++;
          if (strcmp(line, "start") == 0 && !running) {
            running = 1;
            talk_session(ctx, cfd);
            running = 0;
          } else if (strcmp(line, "stop") == 0) {
            /* Handled inside talk_session; here only relevant if idle. */
          } else if (!handle_setting_cmd(ctx, line)) {
            LOG("talk: ctrl: unknown command '%s'", line);
          }
          memmove(cmd, nl + 1, strlen(nl + 1) + 1);
          cmd_len = strlen(cmd);
        }
      } else if (n == 0) {
        /* Ctrl writer closed - nothing more to command. Exit. */
        LOG("talk: ctrl fifo EOF - thread exiting");
        break;
      }
    }
  }
  close(cfd);
  LOG("talk: thread END");
  return NULL;
}

