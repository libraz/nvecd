#include <nvecdclient_c.h>

int main(void) {
  NvecdClientConfig_C config;
  nvecdclient_config_init(&config);
  NvecdClient_C* client = nvecdclient_create(&config);
  if (client == NULL) {
    return 1;
  }
  nvecdclient_destroy(client);
  return 0;
}
