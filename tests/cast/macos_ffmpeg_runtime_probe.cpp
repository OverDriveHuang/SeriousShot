extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
}

int main() {
  return avcodec_version() == LIBAVCODEC_VERSION_INT &&
                 avutil_version() == LIBAVUTIL_VERSION_INT
             ? 0 : 1;
}
