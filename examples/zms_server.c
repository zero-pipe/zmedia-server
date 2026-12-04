/**
 * ZMS 综合媒体服务示例（薄封装，逻辑在 zms_server 接口）。
 *
 *   zms_server [--config config.ini] [--log file] [--seconds N]
 *
 * 单一入口：命令行解析 + 事件钩子 + 服务生命周期全在本文件内。
 */
#include "zms/server.h"
#include "zn/util/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct zms_demo_args {
    const char *config_path;
    const char *log_file_override;
    /** -1 = 一直运行；>= 0 = 运行指定秒数后退出 */
    int seconds;
} zms_demo_args;

static void demo_args_default(zms_demo_args *args)
{
    args->config_path = NULL;
    args->log_file_override = NULL;
    args->seconds = -1;
}

static void demo_usage(const char *prog)
{
    fprintf(stderr, "usage: %s [--config config.ini] [--log file] [--seconds N]\n", prog);
}

static int demo_parse_args(int argc, char **argv, zms_demo_args *args)
{
    demo_args_default(args);
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            args->config_path = argv[++i];
        } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            args->log_file_override = argv[++i];
        } else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            args->seconds = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            demo_usage(argv[0]);
            exit(0);
        } else {
            return 1;
        }
    }
    return 0;
}

static void on_publish(const zms_media_tuple *t, zms_media_origin origin, void *user)
{
    (void)user;
    zn_debug("[hook] on_media_publish %s/%s origin=%s", t->app, t->stream,
              zms_media_origin_str(origin));
}

static void on_publish_fini(const zms_media_tuple *t, zms_media_origin origin, void *user)
{
    (void)user;
    zn_debug("[hook] on_media_publish_fini %s/%s origin=%s", t->app, t->stream,
              zms_media_origin_str(origin));
}

static void on_play(const zms_media_tuple *t, const char *player, void *user)
{
    (void)user;
    zn_debug("[hook] on_media_play %s/%s player=%s", t->app, t->stream, player ? player : "?");
}

static void on_stop(const zms_media_tuple *t, const char *player, void *user)
{
    (void)user;
    zn_debug("[hook] on_media_stop %s/%s player=%s", t->app, t->stream, player ? player : "?");
}

static void on_reader_changed(const zms_media_tuple *t, int count, void *user)
{
    (void)user;
    zn_debug("[hook] on_media_reader_changed %s/%s readers=%d", t->app, t->stream, count);
}

static void on_none_reader(const zms_media_tuple *t, void *user)
{
    (void)user;
    zn_debug("[hook] on_media_none_reader %s/%s", t->app, t->stream);
}

int main(int argc, char **argv)
{
    zms_demo_args args;
    zms_server *srv;
    zms_server_hooks hooks;

    if (demo_parse_args(argc, argv, &args) != 0) {
        demo_usage(argv[0]);
        return 1;
    }

    srv = zms_server_create_from_ini(args.config_path, args.log_file_override);
    if (!srv) {
        return 1;
    }

    memset(&hooks, 0, sizeof(hooks));
    hooks.on_media_publish = on_publish;
    hooks.on_media_publish_fini = on_publish_fini;
    hooks.on_media_play = on_play;
    hooks.on_media_stop = on_stop;
    hooks.on_media_reader_changed = on_reader_changed;
    hooks.on_media_none_reader = on_none_reader;
    (void)zms_server_set_hooks(srv, &hooks);

    if (zms_server_start(srv) != ZN_OK) {
        zms_server_destroy(srv);
        return 1;
    }

    zms_server_print_endpoints(srv);
    zms_server_install_default_signals(srv);
    zms_server_run(srv, args.seconds);

    zms_server_stop(srv);
    zms_server_destroy(srv);
    return 0;
}
