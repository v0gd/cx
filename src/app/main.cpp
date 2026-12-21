#include "app/app.h"

int main(int argument_count, char **arguments) {
    return app_main((const char *const *)arguments, (uint32_t)argument_count);
}
