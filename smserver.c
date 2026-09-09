#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <dirent.h>
#include <ctype.h>
#include <time.h>
#include <stdarg.h>
#ifdef _WIN32
#include <direct.h>
#endif

#define MAX_MSG_SZ 512
#define MAX_NAME_SZ 25
#define MAX_PASS_SZ 35
#define MAX_USERS 200
#define MAX_RECIPIENTS 100
#define MAX_BODY_SZ 65536
#define INBUF_SZ 4096
#define OUTBUF_SZ 131072

typedef struct {
    char username[MAX_NAME_SZ];
    char password[MAX_PASS_SZ];
    int next_id;
} User;

typedef enum {
    MODE_NONE = 0,
    MODE_SEND = 1,
    MODE_RECV = 2
} ClientMode;

typedef enum {
    SEND_EXPECT_FROM = 0,
    SEND_EXPECT_TO = 1,
    SEND_EXPECT_SUB = 2,
    SEND_EXPECT_BODY = 3,
    SEND_READING_BODY = 4
} SendState;

typedef struct {
    int fd;
    ClientMode mode;
    time_t connected_at;
    char inbuf[INBUF_SZ];
    size_t in_len;
    int closing;

    char outbuf[OUTBUF_SZ];
    size_t out_len;
    size_t out_sent;

    SendState send_state;
    char from_name[MAX_MSG_SZ];
    char subject[MAX_MSG_SZ];
    char recipients[MAX_RECIPIENTS][MAX_NAME_SZ];
    int recipient_count;
    char body[MAX_BODY_SZ + 1];
    size_t body_len;
    int body_too_large;

    int auth_attempts;
    int authed;
    int user_index;
    char nonce[9];
} Client;

static void log_line(const char *fmt, ...) {
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", tm_info);

    printf("[%s] ", ts);

    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
}

static int is_valid_username(const char *name) {
    size_t len = strlen(name);
    if (len == 0 || len > 20) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (name[i] < 'a' || name[i] > 'z') {
            return 0;
        }
    }
    return 1;
}

static int is_valid_password(const char *pass) {
    size_t len = strlen(pass);
    if (len == 0 || len > 30) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (!isalnum((unsigned char)pass[i])) {
            return 0;
        }
    }
    return 1;
}

static int ci_compare(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) {
            return ca - cb;
        }
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static char *trim(char *str) {
    while (isspace((unsigned char)*str)) {
        str++;
    }
    if (*str == '\0') {
        return str;
    }
    char *end = str + strlen(str) - 1;
    while (end > str && isspace((unsigned char)*end)) {
        end--;
    }
    end[1] = '\0';
    return str;
}

static int ensure_dir(const char *path) {
#ifdef _WIN32
    if (_mkdir(path) == 0 || errno == EEXIST) {
        return 0;
    }
#else
    if (mkdir(path, 0755) == 0 || errno == EEXIST) {
        return 0;
    }
#endif
    return -1;
}

static int compute_next_id(const char *user_dir) {
    DIR *dir = opendir(user_dir);
    if (!dir) {
        return 1;
    }
    int max_id = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int id = 0;
        if (sscanf(ent->d_name, "%d.txt", &id) == 1) {
            if (id > max_id) {
                max_id = id;
            }
        }
    }
    closedir(dir);
    return max_id + 1;
}

static int read_next_id(const char *user_dir, int *next_id) {
    char path[256];
    snprintf(path, sizeof(path), "%s/.next_id", user_dir);
    FILE *fp = fopen(path, "r");
    if (!fp) {
        return -1;
    }
    int val = 0;
    if (fscanf(fp, "%d", &val) != 1 || val < 1) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    *next_id = val;
    return 0;
}

static int write_next_id(const char *user_dir, int next_id) {
    char path[256];
    snprintf(path, sizeof(path), "%s/.next_id", user_dir);
    FILE *fp = fopen(path, "w");
    if (!fp) {
        return -1;
    }
    fprintf(fp, "%d\n", next_id);
    fclose(fp);
    return 0;
}

static int load_users(const char *userfile, User *users, int *user_count) {
    FILE *fp = fopen(userfile, "r");
    if (!fp) {
        return -1;
    }

    if (ensure_dir("mailboxes") != 0) {
        fclose(fp);
        return -1;
    }

    char line[256];
    int count = 0;
    while (fgets(line, sizeof(line), fp)) {
        char uname[MAX_NAME_SZ] = {0};
        char pass[MAX_PASS_SZ] = {0};
        char extra[8] = {0};
        int fields = sscanf(line, "%24s %34s %7s", uname, pass, extra);
        if (fields != 2) {
            fclose(fp);
            return -1;
        }
        if (!is_valid_username(uname) || !is_valid_password(pass)) {
            fclose(fp);
            return -1;
        }
        if (count >= MAX_USERS) {
            fclose(fp);
            return -1;
        }
        strncpy(users[count].username, uname, sizeof(users[count].username) - 1);
        strncpy(users[count].password, pass, sizeof(users[count].password) - 1);

        char user_dir[256];
        snprintf(user_dir, sizeof(user_dir), "mailboxes/%s", users[count].username);
        if (ensure_dir(user_dir) != 0) {
            fclose(fp);
            return -1;
        }
        if (read_next_id(user_dir, &users[count].next_id) != 0) {
            users[count].next_id = compute_next_id(user_dir);
            if (write_next_id(user_dir, users[count].next_id) != 0) {
                fclose(fp);
                return -1;
            }
        }
        count++;
    }
    fclose(fp);
    *user_count = count;
    return 0;
}

static int find_user_index(User *users, int user_count, const char *name) {
    for (int i = 0; i < user_count; i++) {
        if (ci_compare(users[i].username, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void request_close(Client *client);

static int queue_data(Client *client, const char *buf, size_t len) {
    if (len == 0) {
        return 0;
    }
    if (client->out_len + len > OUTBUF_SZ) {
        return -1;
    }
    memcpy(client->outbuf + client->out_len, buf, len);
    client->out_len += len;
    return 0;
}

static int queue_line(Client *client, const char *line) {
    if (queue_data(client, line, strlen(line)) != 0) {
        request_close(client);
        return -1;
    }
    if (queue_data(client, "\r\n", 2) != 0) {
        request_close(client);
        return -1;
    }
    return 0;
}

static int flush_client_output(Client *client) {
    while (client->out_sent < client->out_len) {
        ssize_t sent = send(client->fd,
                            client->outbuf + client->out_sent,
                            client->out_len - client->out_sent,
                            0);
        if (sent < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            return -1;
        }
        if (sent == 0) {
            return -1;
        }
        client->out_sent += (size_t)sent;
    }
    client->out_len = 0;
    client->out_sent = 0;
    return 0;
}

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }
    return 0;
}

static unsigned long djb2(const char *str) {
    unsigned long hash = 5381;
    int c;
    while ((c = *str++)) {
        hash = ((hash << 5) + hash) + (unsigned char)c;
    }
    return hash;
}

static void generate_nonce(char *out, size_t len) {
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    size_t alpha_len = sizeof(alphabet) - 1;
    for (size_t i = 0; i + 1 < len; i++) {
        out[i] = alphabet[rand() % alpha_len];
    }
    out[len - 1] = '\0';
}

static int store_mail(User *users, int user_count,
                      const char *from,
                      char recipients[][MAX_NAME_SZ],
                      int recipient_count,
                      const char *subject,
                      const char *body) {
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    char date_str[32];
    strftime(date_str, sizeof(date_str), "%Y-%m-%d %H:%M:%S", tm_info);

    char to_list[MAX_MSG_SZ] = {0};
    for (int i = 0; i < recipient_count; i++) {
        if (i > 0) {
            strncat(to_list, ", ", sizeof(to_list) - strlen(to_list) - 1);
        }
        strncat(to_list, recipients[i], sizeof(to_list) - strlen(to_list) - 1);
    }

    if (ensure_dir("mailboxes") != 0) {
        return -1;
    }

    for (int i = 0; i < recipient_count; i++) {
        int idx = find_user_index(users, user_count, recipients[i]);
        if (idx < 0) {
            continue;
        }
        char user_dir[256];
        snprintf(user_dir, sizeof(user_dir), "mailboxes/%s", users[idx].username);
        if (ensure_dir(user_dir) != 0) {
            return -1;
        }
        char filepath[256];
        snprintf(filepath, sizeof(filepath), "mailboxes/%s/%d.txt",
                 users[idx].username, users[idx].next_id);

        FILE *fp = fopen(filepath, "w");
        if (!fp) {
            return -1;
        }
        fprintf(fp, "From: %s\n", from);
        fprintf(fp, "To: %s\n", to_list);
        fprintf(fp, "Subject: %s\n", subject);
        fprintf(fp, "Date: %s\n", date_str);
        fprintf(fp, "---\n");
        fprintf(fp, "%s", body);
        fclose(fp);

        users[idx].next_id++;
        if (write_next_id(user_dir, users[idx].next_id) != 0) {
            return -1;
        }
    }
    return 0;
}

static int parse_header_value(const char *line, const char *prefix, char *out, size_t out_sz) {
    size_t prefix_len = strlen(prefix);
    if (strncmp(line, prefix, prefix_len) != 0) {
        return -1;
    }
    const char *val = line + prefix_len;
    while (*val == ' ') {
        val++;
    }
    strncpy(out, val, out_sz - 1);
    out[out_sz - 1] = '\0';
    return 0;
}

static int msg_id_from_name(const char *name, int *out_id) {
    return sscanf(name, "%d.txt", out_id) == 1;
}

static int msg_filter(const struct dirent *ent) {
    int id = 0;
    return msg_id_from_name(ent->d_name, &id);
}

static int msg_compare(const struct dirent **a, const struct dirent **b) {
    int id_a = 0;
    int id_b = 0;
    msg_id_from_name((*a)->d_name, &id_a);
    msg_id_from_name((*b)->d_name, &id_b);
    return (id_a > id_b) - (id_a < id_b);
}

static int list_message_ids(const char *user_dir, int **out_ids, int *out_count) {
    struct dirent **namelist = NULL;
    int count = scandir(user_dir, &namelist, msg_filter, msg_compare);
    if (count < 0) {
        *out_ids = NULL;
        *out_count = 0;
        return -1;
    }
    int *ids = malloc(sizeof(int) * (size_t)count);
    if (!ids) {
        for (int i = 0; i < count; i++) {
            free(namelist[i]);
        }
        free(namelist);
        return -1;
    }
    for (int i = 0; i < count; i++) {
        msg_id_from_name(namelist[i]->d_name, &ids[i]);
        free(namelist[i]);
    }
    free(namelist);
    *out_ids = ids;
    *out_count = count;
    return 0;
}

static int send_mail_file(Client *client, const char *filepath) {
    FILE *fp = fopen(filepath, "r");
    if (!fp) {
        return -1;
    }
    if (queue_line(client, "OK") != 0) {
        fclose(fp);
        return -1;
    }
    char line[MAX_MSG_SZ + 2];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) {
            line[len - 1] = '\0';
            len--;
        }
        if (line[0] == '.') {
            if (queue_data(client, ".", 1) != 0) {
                fclose(fp);
                return -1;
            }
        }
        if (queue_line(client, line) != 0) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return queue_line(client, ".");
}

static void reset_send_state(Client *client) {
    client->send_state = SEND_EXPECT_FROM;
    client->from_name[0] = '\0';
    client->subject[0] = '\0';
    client->recipient_count = 0;
    client->body_len = 0;
    client->body_too_large = 0;
}

static void close_client_now(Client *client) {
    if (client->fd >= 0) {
        close(client->fd);
        client->fd = -1;
    }
    client->closing = 1;
}

static void request_close(Client *client) {
    client->closing = 1;
}

static void handle_send_line(Client *client, User *users, int user_count, const char *line) {
    if (strcmp(line, "QUIT") == 0) {
        queue_line(client, "BYE");
        log_line("Client disconnected");
        request_close(client);
        return;
    }

    if (client->send_state == SEND_EXPECT_FROM) {
        if (strncmp(line, "FROM", 4) == 0) {
            char name_buf[MAX_MSG_SZ];
            strncpy(name_buf, line + 4, sizeof(name_buf) - 1);
            name_buf[sizeof(name_buf) - 1] = '\0';
            char *name = trim(name_buf);
            strncpy(client->from_name, name, sizeof(client->from_name) - 1);
            client->from_name[sizeof(client->from_name) - 1] = '\0';
            queue_line(client, "OK Sender accepted");
            client->recipient_count = 0;
            client->subject[0] = '\0';
            client->send_state = SEND_EXPECT_TO;
        } else {
            queue_line(client, "ERR Bad sequence");
        }
        return;
    }

    if (client->send_state == SEND_EXPECT_TO) {
        if (strncmp(line, "TO", 2) == 0) {
            char uname_buf[MAX_NAME_SZ + 8];
            strncpy(uname_buf, line + 2, sizeof(uname_buf) - 1);
            uname_buf[sizeof(uname_buf) - 1] = '\0';
            char *uname = trim(uname_buf);
            if (*uname == '\0') {
                queue_line(client, "ERR No such user");
                return;
            }
            int idx = find_user_index(users, user_count, uname);
            if (idx >= 0) {
                int dup = 0;
                for (int i = 0; i < client->recipient_count; i++) {
                    if (ci_compare(client->recipients[i], users[idx].username) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup && client->recipient_count < MAX_RECIPIENTS) {
                    strncpy(client->recipients[client->recipient_count], users[idx].username,
                            sizeof(client->recipients[client->recipient_count]) - 1);
                    client->recipients[client->recipient_count][MAX_NAME_SZ - 1] = '\0';
                    client->recipient_count++;
                }
                queue_line(client, "OK Recipient accepted");
            } else {
                queue_line(client, "ERR No such user");
            }
            return;
        }
        if (strncmp(line, "SUB", 3) == 0) {
            if (client->recipient_count == 0) {
                queue_line(client, "ERR Bad sequence");
                return;
            }
            char sub_buf[MAX_MSG_SZ];
            strncpy(sub_buf, line + 3, sizeof(sub_buf) - 1);
            sub_buf[sizeof(sub_buf) - 1] = '\0';
            char *sub = trim(sub_buf);
            if (*sub == '\0') {
                strncpy(client->subject, "(no subject)", sizeof(client->subject) - 1);
            } else {
                strncpy(client->subject, sub, sizeof(client->subject) - 1);
            }
            client->subject[sizeof(client->subject) - 1] = '\0';
            queue_line(client, "OK Subject accepted");
            client->send_state = SEND_EXPECT_BODY;
            return;
        }
        queue_line(client, "ERR Bad sequence");
        return;
    }

    if (client->send_state == SEND_EXPECT_BODY) {
        if (strcmp(line, "BODY") == 0) {
            if (client->recipient_count == 0) {
                queue_line(client, "ERR No valid recipients");
                reset_send_state(client);
                return;
            }
            queue_line(client, "OK Send body, end with CRLF.CRLF");
            client->send_state = SEND_READING_BODY;
            client->body_len = 0;
            client->body_too_large = 0;
            return;
        }
        queue_line(client, "ERR Bad sequence");
        return;
    }

    if (client->send_state == SEND_READING_BODY) {
        if (strcmp(line, ".") == 0) {
            client->body[client->body_len] = '\0';
            if (client->body_too_large) {
                queue_line(client, "ERR Body too large");
                reset_send_state(client);
                return;
            }
            if (store_mail(users, user_count, client->from_name, client->recipients,
                           client->recipient_count, client->subject, client->body) != 0) {
                queue_line(client, "ERR Storage failed");
                reset_send_state(client);
                return;
            }
            char ok_msg[64];
            snprintf(ok_msg, sizeof(ok_msg), "OK Delivered to %d mailboxes",
                     client->recipient_count);
            queue_line(client, ok_msg);
            log_line("Mail delivered from \"%s\" to %d recipient(s)",
                     client->from_name, client->recipient_count);
            reset_send_state(client);
            return;
        }

        const char *body_line = line;
        if (body_line[0] == '.') {
            body_line++;
        }
        size_t line_len = strlen(body_line);
        if (client->body_len + line_len + 1 > MAX_BODY_SZ) {
            client->body_too_large = 1;
        } else {
            memcpy(client->body + client->body_len, body_line, line_len);
            client->body_len += line_len;
            client->body[client->body_len++] = '\n';
        }
        return;
    }
}

static void handle_recv_line(Client *client, User *users, int user_count, const char *line) {
    if (!client->authed) {
        if (strncmp(line, "AUTH", 4) == 0) {
            char uname[MAX_NAME_SZ] = {0};
            char hash_str[64] = {0};
            if (sscanf(line, "AUTH %24s %63s", uname, hash_str) != 2) {
                queue_line(client, "ERR Authentication failed");
                client->auth_attempts++;
            } else {
                int idx = find_user_index(users, user_count, uname);
                if (idx < 0) {
                    queue_line(client, "ERR Authentication failed");
                    client->auth_attempts++;
                } else {
                    char combo[MAX_PASS_SZ + 16];
                    snprintf(combo, sizeof(combo), "%s%s", users[idx].password, client->nonce);
                    unsigned long expected = djb2(combo);
                    unsigned long provided = strtoul(hash_str, NULL, 10);
                    if (expected == provided) {
                        client->authed = 1;
                        client->user_index = idx;
                        char ok_msg[64];
                        snprintf(ok_msg, sizeof(ok_msg), "OK Welcome %s", users[idx].username);
                        queue_line(client, ok_msg);
                        log_line("Authentication successful for user %s", users[idx].username);
                        return;
                    }
                    queue_line(client, "ERR Authentication failed");
                    client->auth_attempts++;
                }
            }

            if (client->auth_attempts >= 3) {
                queue_line(client, "ERR Too many failures");
                log_line("Authentication failed: too many attempts");
                request_close(client);
            }
        } else {
            queue_line(client, "ERR Authentication failed");
        }
        return;
    }

    if (strcmp(line, "QUIT") == 0) {
        queue_line(client, "BYE");
        log_line("Client disconnected");
        request_close(client);
        return;
    }

    if (strcmp(line, "COUNT") == 0) {
        char user_dir[256];
        snprintf(user_dir, sizeof(user_dir), "mailboxes/%s", users[client->user_index].username);
        int *ids = NULL;
        int count = 0;
        if (list_message_ids(user_dir, &ids, &count) != 0) {
            queue_line(client, "ERR Storage failed");
            return;
        }
        free(ids);
        char msg[64];
        snprintf(msg, sizeof(msg), "OK %d", count);
        queue_line(client, msg);
        return;
    }

    if (strcmp(line, "LIST") == 0) {
        char user_dir[256];
        snprintf(user_dir, sizeof(user_dir), "mailboxes/%s", users[client->user_index].username);
        int *ids = NULL;
        int count = 0;
        if (list_message_ids(user_dir, &ids, &count) != 0) {
            queue_line(client, "ERR Storage failed");
            return;
        }
        char header[64];
        snprintf(header, sizeof(header), "OK %d messages", count);
        queue_line(client, header);
        for (int i = 0; i < count; i++) {
            char filepath[256];
            snprintf(filepath, sizeof(filepath), "%s/%d.txt", user_dir, ids[i]);
            FILE *fp = fopen(filepath, "r");
            if (!fp) {
                continue;
            }
            char from[MAX_MSG_SZ] = {0};
            char subject[MAX_MSG_SZ] = {0};
            char date[MAX_MSG_SZ] = {0};
            char linebuf[MAX_MSG_SZ + 2];
            while (fgets(linebuf, sizeof(linebuf), fp)) {
                if (strncmp(linebuf, "From:", 5) == 0) {
                    parse_header_value(linebuf, "From:", from, sizeof(from));
                } else if (strncmp(linebuf, "Subject:", 8) == 0) {
                    parse_header_value(linebuf, "Subject:", subject, sizeof(subject));
                } else if (strncmp(linebuf, "Date:", 5) == 0) {
                    parse_header_value(linebuf, "Date:", date, sizeof(date));
                } else if (strncmp(linebuf, "---", 3) == 0) {
                    break;
                }
            }
            fclose(fp);

            char msg[MAX_MSG_SZ];
            snprintf(msg, sizeof(msg), "%d\t%s\t%s\t%s", ids[i], from, subject, date);
            queue_line(client, msg);
        }
        free(ids);
        queue_line(client, ".");
        log_line("User %s LIST mailbox", users[client->user_index].username);
        return;
    }

    if (strncmp(line, "READ", 4) == 0) {
        int id = 0;
        if (sscanf(line, "READ %d", &id) != 1 || id <= 0) {
            queue_line(client, "ERR No such message");
            return;
        }
        char filepath[256];
        snprintf(filepath, sizeof(filepath), "mailboxes/%s/%d.txt",
                 users[client->user_index].username, id);
        if (access(filepath, F_OK) != 0) {
            queue_line(client, "ERR No such message");
            return;
        }
        if (send_mail_file(client, filepath) != 0) {
            close_client_now(client);
            return;
        }
        log_line("User %s READ message %d", users[client->user_index].username, id);
        return;
    }

    if (strncmp(line, "DELETE", 6) == 0) {
        int id = 0;
        if (sscanf(line, "DELETE %d", &id) != 1 || id <= 0) {
            queue_line(client, "ERR No such message");
            return;
        }
        char filepath[256];
        snprintf(filepath, sizeof(filepath), "mailboxes/%s/%d.txt",
                 users[client->user_index].username, id);
        if (unlink(filepath) != 0) {
            queue_line(client, "ERR No such message");
            return;
        }
        queue_line(client, "OK Deleted");
        log_line("User %s DELETE message %d", users[client->user_index].username, id);
        return;
    }

    queue_line(client, "ERR Unknown command");
}

static void handle_client_line(Client *client, User *users, int user_count, const char *line) {
    if (client->mode == MODE_NONE) {
        if (strcmp(line, "MODE SEND") == 0) {
            client->mode = MODE_SEND;
            queue_line(client, "OK");
            reset_send_state(client);
            log_line("Client selected MODE SEND");
            return;
        }
        if (strcmp(line, "MODE RECV") == 0) {
            client->mode = MODE_RECV;
            queue_line(client, "OK");
            generate_nonce(client->nonce, sizeof(client->nonce));
            char msg[64];
            snprintf(msg, sizeof(msg), "AUTH REQUIRED %s", client->nonce);
            queue_line(client, msg);
            log_line("Client selected MODE RECV");
            return;
        }
        queue_line(client, "ERR Unknown mode");
        log_line("Client selected unknown mode: %s", line);
        request_close(client);
        return;
    }

    if (client->mode == MODE_SEND) {
        handle_send_line(client, users, user_count, line);
        return;
    }
    if (client->mode == MODE_RECV) {
        handle_recv_line(client, users, user_count, line);
        return;
    }
}

static int process_client_input(Client *client, User *users, int user_count) {
    char tmp[1024];
    while (1) {
        ssize_t n = recv(client->fd, tmp, sizeof(tmp), 0);
        if (n == 0) {
            close_client_now(client);
            return -1;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            close_client_now(client);
            return -1;
        }
        if (client->in_len + (size_t)n >= sizeof(client->inbuf)) {
            queue_line(client, "ERR Line too long");
            request_close(client);
            return -1;
        }
        memcpy(client->inbuf + client->in_len, tmp, (size_t)n);
        client->in_len += (size_t)n;

        size_t start = 0;
        for (size_t i = 0; i < client->in_len; i++) {
            if (client->inbuf[i] == '\n') {
                size_t line_len = i - start;
                if (line_len >= MAX_MSG_SZ) {
                    queue_line(client, "ERR Line too long");
                    request_close(client);
                    return -1;
                }
                char line[MAX_MSG_SZ];
                memcpy(line, client->inbuf + start, line_len);
                line[line_len] = '\0';
                if (line_len > 0 && line[line_len - 1] == '\r') {
                    line[line_len - 1] = '\0';
                }
                handle_client_line(client, users, user_count, line);
                if (client->closing) {
                    return -1;
                }
                start = i + 1;
            }
        }
        if (start > 0) {
            memmove(client->inbuf, client->inbuf + start, client->in_len - start);
            client->in_len -= start;
        }
    }
    return 0;
}

int main(int argc, char *argv[]) {
    int portno;
    char *userfile;

    if (argc < 3) {
        perror("args in the format <portno> <userfile>");
        return 1;
    }

    portno = atoi(argv[1]);
    userfile = argv[2];

    User users[MAX_USERS];
    int user_count = 0;
    if (load_users(userfile, users, &user_count) != 0) {
        perror("failed to load userfile");
        return 1;
    }
    log_line("Loaded %d users from %s", user_count, userfile);

    srand((unsigned int)time(NULL));

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server_addr;

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(portno);
    server_addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(listen_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        perror("bind failed");
        exit(1);
    }
    if (listen(listen_fd, 5) < 0) {
        perror("listen failed");
        exit(1);
    }

    if (set_nonblocking(listen_fd) != 0) {
        perror("failed to set nonblocking");
        exit(1);
    }

    log_line("Server started on port %d", portno);

    Client *clients = calloc(FD_SETSIZE, sizeof(Client));
    if (!clients) {
        perror("failed to allocate clients");
        close(listen_fd);
        return 1;
    }
    for (int i = 0; i < FD_SETSIZE; i++) {
        clients[i].fd = -1;
        clients[i].user_index = -1;
    }

    while (1) {
        fd_set readfds;
        fd_set writefds;
        FD_ZERO(&readfds);
        FD_ZERO(&writefds);
        FD_SET(listen_fd, &readfds);
        int max_fd = listen_fd;

        for (int i = 0; i < FD_SETSIZE; i++) {
            if (clients[i].fd >= 0) {
                FD_SET(clients[i].fd, &readfds);
                if (clients[i].out_len > clients[i].out_sent) {
                    FD_SET(clients[i].fd, &writefds);
                }
                if (clients[i].fd > max_fd) {
                    max_fd = clients[i].fd;
                }
            }
        }

        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        int ready = select(max_fd + 1, &readfds, &writefds, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select failed");
            break;
        }

        if (FD_ISSET(listen_fd, &readfds)) {
            struct sockaddr_in client_addr;
            socklen_t client_len = sizeof(client_addr);
            int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
            if (client_fd >= 0) {
                if (set_nonblocking(client_fd) != 0) {
                    close(client_fd);
                } else {
                    int slot = -1;
                    for (int i = 0; i < FD_SETSIZE; i++) {
                        if (clients[i].fd < 0) {
                            slot = i;
                            break;
                        }
                    }
                    if (slot < 0) {
                        close(client_fd);
                    } else {
                        clients[slot].fd = client_fd;
                        clients[slot].mode = MODE_NONE;
                        clients[slot].connected_at = time(NULL);
                        clients[slot].in_len = 0;
                        clients[slot].closing = 0;
                        clients[slot].auth_attempts = 0;
                        clients[slot].authed = 0;
                        clients[slot].user_index = -1;
                        reset_send_state(&clients[slot]);

                        char client_ip[INET_ADDRSTRLEN];
                        inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));
                        log_line("New connection from %s:%d", client_ip,
                                 ntohs(client_addr.sin_port));
                        queue_line(&clients[slot], "WELCOME SimpleMail v1.0");
                    }
                }
            }
        }

        time_t now = time(NULL);
        for (int i = 0; i < FD_SETSIZE; i++) {
            if (clients[i].fd < 0) {
                continue;
            }
            if (clients[i].mode == MODE_NONE && now - clients[i].connected_at > 30) {
                log_line("Mode selection timeout, closing connection");
                close_client_now(&clients[i]);
                continue;
            }
            if (FD_ISSET(clients[i].fd, &readfds)) {
                process_client_input(&clients[i], users, user_count);
            }
            if (clients[i].fd >= 0 && FD_ISSET(clients[i].fd, &writefds)) {
                if (flush_client_output(&clients[i]) != 0) {
                    close_client_now(&clients[i]);
                }
            }
            if (clients[i].closing && clients[i].out_len == clients[i].out_sent) {
                close_client_now(&clients[i]);
                clients[i].out_len = 0;
                clients[i].out_sent = 0;
                clients[i].closing = 0;
                clients[i].in_len = 0;
            }
        }
    }

    close(listen_fd);
    free(clients);
    return 0;
}