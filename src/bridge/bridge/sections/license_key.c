/* ---- TUTK SDK license key ----
 *
 * The TUTK SDK requires a vendor-issued license key. We load it at
 * runtime from a file path supplied via VTECH_LICENSE_KEY_FILE.
 *
 * Obtain the key only from software you are lawfully entitled to inspect.
 * This repository never ships vendor keys, credentials, or proprietary SDK
 * binaries. */
/* Parse the license-key file. Accepts either:
 *   - a raw single-line key, OR
 *   - a dotenv-style annotated file with `# comments`, blank lines, and
 *     a `LICENSE_KEY=VALUE` (or `KEY=VALUE`) entry, optionally quoted.
 * Returns malloc'd key string; caller frees. NULL on any error. */
static char *load_license_key(const char *path) {
  FILE *fp = fopen(path, "r");
  if (!fp)
    return NULL;
  char line[4096];
  char *result = NULL;
  while (fgets(line, sizeof(line), fp)) {
    /* Skip leading whitespace, comment lines, blank lines */
    char *p = line;
    while (*p == ' ' || *p == '\t')
      p++;
    if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0')
      continue;

    /* Strip trailing whitespace */
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ' ||
                     p[n - 1] == '\t')) {
      p[--n] = '\0';
    }
    if (n == 0)
      continue;

    /* Accept explicit dotenv-style prefixes, but preserve '=' padding in a
     * raw license string. */
    char *value = p;
    if (strncmp(p, "LICENSE_KEY=", 12) == 0)
      value = p + 12;
    else if (strncmp(p, "KEY=", 4) == 0)
      value = p + 4;

    /* Strip surrounding double or single quotes. */
    size_t vlen = strlen(value);
    if (vlen >= 2 && (value[0] == '"' || value[0] == '\'') &&
        value[vlen - 1] == value[0]) {
      value[vlen - 1] = '\0';
      value++;
    }

    result = strdup(value);
    break;
  }
  fclose(fp);
  return result;
}

