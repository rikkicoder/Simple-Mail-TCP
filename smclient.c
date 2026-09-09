#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>

#define MAX_MSG_SZ 512
#define MAX_NAME_SZ 25
#define INBUF_SZ 4096

typedef struct {
    char buf[INBUF_SZ];
    size_t len;
} LineBuffer;

static int send_all(int fd, const char *buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        ssize_t sent = send(fd, buf + total, len - total, 0);
        if (sent <= 0) {
            return -1;
        }
        total += (size_t)sent;
    }
    return 0;
}

static int send_line(int fd, const char *line) {
    if (send_all(fd, line, strlen(line)) != 0) {
        return -1;
    }
    return send_all(fd, "\r\n", 2);
}

static int recv_line_buf(int fd, LineBuffer *lb, char *out, size_t max_len) {
    while (1) {
        for (size_t i = 0; i < lb->len; i++) {
            if (lb->buf[i] == '\n') {
                size_t line_len = i;
                if (line_len >= max_len) {
                    return -1;
                }
                memcpy(out, lb->buf, line_len);
                out[line_len] = '\0';
                if (line_len > 0 && out[line_len - 1] == '\r') {
                    out[line_len - 1] = '\0';
                }
                size_t remaining = lb->len - (i + 1);
                memmove(lb->buf, lb->buf + i + 1, remaining);
                lb->len = remaining;
                return 0;
            }
        }

        if (lb->len >= sizeof(lb->buf)) {
            return -1;
        }

        ssize_t recvd = recv(fd, lb->buf + lb->len, sizeof(lb->buf) - lb->len, 0);
        if (recvd <= 0) {
            return -1;
        }
        lb->len += (size_t)recvd;
    }
}

static int send_and_expect(int fd, LineBuffer *lb,
                           const char *cmd,
                           const char *expect_prefix,
                           char *out_resp,
                           size_t out_sz) {
    if (cmd) {
        if (send_line(fd, cmd) != 0) {
            return -1;
        }
    }
    if (recv_line_buf(fd, lb, out_resp, out_sz) != 0) {
        return -1;
    }
    if (expect_prefix) {
        size_t len = strlen(expect_prefix);
        if (strncmp(out_resp, expect_prefix, len) != 0) {
            return -1;
        }
    }
    return 0;
}

static void trim_newline(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[len - 1] = '\0';
        len--;
    }
}

static int read_menu_choice(int min_val, int max_val) {
    char line[32];
    while (1) {
        printf("> ");
        if (!fgets(line, sizeof(line), stdin)) {
            return max_val;
        }
        char *end = NULL;
        long val = strtol(line, &end, 10);
        if (val >= min_val && val <= max_val) {
            return (int)val;
        }
    }
}

static int connect_server(const char *server_ip, int portno) {
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server_addr;

    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(portno);
    inet_pton(AF_INET, server_ip, &server_addr.sin_addr);

    if (connect(sockfd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        close(sockfd);
        return -1;
    }
    return sockfd;
}

static unsigned long djb2_hash(const char *str) {
    unsigned long hash = 5381;
    int c;
    while ((c = *str++)) {
        hash = ((hash << 5) + hash) + (unsigned char)c;
    }
    return hash;
}

static int smtp2_send_mail(const char *server_ip, int portno) {
    int sockfd = connect_server(server_ip, portno);
    if (sockfd < 0) {
        perror("Connection failed");
        return -1;
    }

    char sendmsg[MAX_MSG_SZ];
    char recvmsg[MAX_MSG_SZ];

    LineBuffer lb = {0};

    if (send_and_expect(sockfd, &lb, NULL, NULL, recvmsg, sizeof(recvmsg)) != 0) {
        close(sockfd);
        return -1;
    }

    if (send_and_expect(sockfd, &lb, "MODE SEND", "OK", recvmsg, sizeof(recvmsg)) != 0) {
        printf("Error: server refused MODE SEND.\n");
        close(sockfd);
        return -1;
    }

    printf("From (your name): ");
    char name[MAX_MSG_SZ];
    if (!fgets(name, sizeof(name), stdin)) {
        close(sockfd);
        return -1;
    }
    trim_newline(name);
    snprintf(sendmsg, sizeof(sendmsg), "FROM %s", name);
    if (send_and_expect(sockfd, &lb, sendmsg, "OK", recvmsg, sizeof(recvmsg)) != 0) {
        printf("Error: sender rejected.\n");
        close(sockfd);
        return -1;
    }

    int accepted = 0;
    while (1) {
        char recipient[MAX_NAME_SZ];
        printf("To (recipient username, empty line to finish): ");
        if (!fgets(recipient, sizeof(recipient), stdin)) {
            close(sockfd);
            return -1;
        }
        trim_newline(recipient);

        if (recipient[0] == '\0') {
            if (accepted == 0) {
                printf("You need at least one valid recipient.\n");
                continue;
            }
            break;
        }

        snprintf(sendmsg, sizeof(sendmsg), "TO %s", recipient);
        if (send_and_expect(sockfd, &lb, sendmsg, NULL, recvmsg, sizeof(recvmsg)) != 0) {
            close(sockfd);
            return -1;
        }
        if (strncmp(recvmsg, "OK", 2) == 0) {
            printf("\t-> Recipient '%s' accepted.\n", recipient);
            accepted++;
        } else if (strncmp(recvmsg, "ERR", 3) == 0) {
            printf("\t-> Error: user '%s' does not exist on this server.\n", recipient);
        }
    }

    printf("Subject: ");
    char subject[MAX_MSG_SZ];
    if (!fgets(subject, sizeof(subject), stdin)) {
        close(sockfd);
        return -1;
    }
    trim_newline(subject);
    if (subject[0] == '\0') {
        snprintf(sendmsg, sizeof(sendmsg), "SUB");
    } else {
        snprintf(sendmsg, sizeof(sendmsg), "SUB %s", subject);
    }
    if (send_and_expect(sockfd, &lb, sendmsg, "OK", recvmsg, sizeof(recvmsg)) != 0) {
        printf("Error: subject rejected.\n");
        close(sockfd);
        return -1;
    }

    if (send_and_expect(sockfd, &lb, "BODY", NULL, recvmsg, sizeof(recvmsg)) != 0) {
        close(sockfd);
        return -1;
    }
    if (strncmp(recvmsg, "ERR", 3) == 0) {
        printf("Error: %s\n", recvmsg + 4);
        send_line(sockfd, "QUIT");
        close(sockfd);
        return -1;
    }

    printf("Body (type '.' on a line by itself to finish):\n");
    while (1) {
        char body_line[MAX_MSG_SZ];
        if (!fgets(body_line, sizeof(body_line), stdin)) {
            close(sockfd);
            return -1;
        }
        trim_newline(body_line);

        if (strcmp(body_line, ".") == 0) {
            send_line(sockfd, ".");
            break;
        }

        if (body_line[0] == '.') {
            snprintf(sendmsg, sizeof(sendmsg), ".%s", body_line);
        } else {
            snprintf(sendmsg, sizeof(sendmsg), "%s", body_line);
        }
        send_line(sockfd, sendmsg);
    }

    if (send_and_expect(sockfd, &lb, NULL, NULL, recvmsg, sizeof(recvmsg)) == 0 && strncmp(recvmsg, "OK", 2) == 0) {
        int delivered = 0;
        sscanf(recvmsg, "OK Delivered to %d", &delivered);
        printf("Mail delivered to %d recipient(s).\n", delivered);
    } else if (strncmp(recvmsg, "ERR", 3) == 0) {
        printf("Error: %s\n", recvmsg + 4);
    }

    send_line(sockfd, "QUIT");
    send_and_expect(sockfd, &lb, NULL, NULL, recvmsg, sizeof(recvmsg));
    close(sockfd);
    return 0;
}

static int read_int_prompt(const char *prompt) {
    char line[32];
    while (1) {
        printf("%s", prompt);
        if (!fgets(line, sizeof(line), stdin)) {
            return -1;
        }
        char *end = NULL;
        long val = strtol(line, &end, 10);
        if (val > 0) {
            return (int)val;
        }
    }
}

static int smp_check_mailbox(const char *server_ip, int portno) {
    int sockfd = connect_server(server_ip, portno);
    if (sockfd < 0) {
        perror("Connection failed");
        return -1;
    }

    char sendmsg[MAX_MSG_SZ];
    char recvmsg[MAX_MSG_SZ];

    LineBuffer lb = {0};

    if (send_and_expect(sockfd, &lb, NULL, NULL, recvmsg, sizeof(recvmsg)) != 0) {
        close(sockfd);
        return -1;
    }

    if (send_and_expect(sockfd, &lb, "MODE RECV", "OK", recvmsg, sizeof(recvmsg)) != 0) {
        printf("Error: server refused MODE RECV.\n");
        close(sockfd);
        return -1;
    }

    if (send_and_expect(sockfd, &lb, NULL, "AUTH REQUIRED", recvmsg, sizeof(recvmsg)) != 0) {
        printf("Error: server did not require auth.\n");
        close(sockfd);
        return -1;
    }

    char nonce[16] = {0};
    sscanf(recvmsg, "AUTH REQUIRED %15s", nonce);
    int authed = 0;
    char username[MAX_NAME_SZ];

    while (!authed) {
        printf("Username: ");
        if (!fgets(username, sizeof(username), stdin)) {
            close(sockfd);
            return -1;
        }
        trim_newline(username);
        printf("Password: ");
        char password[MAX_MSG_SZ];
        if (!fgets(password, sizeof(password), stdin)) {
            close(sockfd);
            return -1;
        }
        trim_newline(password);

        char combo[MAX_MSG_SZ];
        snprintf(combo, sizeof(combo), "%s%s", password, nonce);
        unsigned long hash = djb2_hash(combo);
        snprintf(sendmsg, sizeof(sendmsg), "AUTH %s %lu", username, hash);
        if (send_and_expect(sockfd, &lb, sendmsg, NULL, recvmsg, sizeof(recvmsg)) != 0) {
            close(sockfd);
            return -1;
        }
        if (strncmp(recvmsg, "OK", 2) == 0) {
            authed = 1;
            printf("Welcome, %s!\n", username);
        } else if (strcmp(recvmsg, "ERR Too many failures") == 0) {
            printf("Authentication failed too many times.\n");
            close(sockfd);
            return -1;
        } else {
            printf("Authentication failed. Try again.\n");
        }
    }

    int message_count = 0;
    if (send_and_expect(sockfd, &lb, "COUNT", "OK", recvmsg, sizeof(recvmsg)) == 0) {
        sscanf(recvmsg, "OK %d", &message_count);
    }

    while (1) {
        printf("Mailbox for %s (%d message%s)\n", username, message_count,
               message_count == 1 ? "" : "s");
        printf("1. List all messages\n2. Read a message\n3. Delete a message\n4. Logout\n");
        int choice = read_menu_choice(1, 4);

        if (choice == 1) {
            if (send_and_expect(sockfd, &lb, "LIST", "OK", recvmsg, sizeof(recvmsg)) != 0) {
                printf("Error: failed to list messages.\n");
                continue;
            }
            printf("ID\tFrom\tSubject\tDate\n");
            while (1) {
                if (recv_line_buf(sockfd, &lb, recvmsg, sizeof(recvmsg)) != 0) {
                    break;
                }
                if (strcmp(recvmsg, ".") == 0) {
                    break;
                }
                printf("%s\n", recvmsg);
            }
        } else if (choice == 2) {
            int id = read_int_prompt("Enter message ID: ");
            if (id <= 0) {
                continue;
            }
            snprintf(sendmsg, sizeof(sendmsg), "READ %d", id);
            if (send_and_expect(sockfd, &lb, sendmsg, NULL, recvmsg, sizeof(recvmsg)) != 0) {
                printf("Error: failed to read message.\n");
                continue;
            }
            if (strncmp(recvmsg, "ERR", 3) == 0) {
                printf("Error: %s\n", recvmsg + 4);
                continue;
            }
            while (1) {
                if (recv_line_buf(sockfd, &lb, recvmsg, sizeof(recvmsg)) != 0) {
                    break;
                }
                if (strcmp(recvmsg, ".") == 0) {
                    break;
                }
                if (recvmsg[0] == '.') {
                    printf("%s\n", recvmsg + 1);
                } else {
                    printf("%s\n", recvmsg);
                }
            }
        } else if (choice == 3) {
            int id = read_int_prompt("Enter message ID: ");
            if (id <= 0) {
                continue;
            }
            snprintf(sendmsg, sizeof(sendmsg), "DELETE %d", id);
            if (send_and_expect(sockfd, &lb, sendmsg, NULL, recvmsg, sizeof(recvmsg)) != 0) {
                printf("Error: failed to delete message.\n");
                continue;
            }
            if (strncmp(recvmsg, "OK", 2) == 0) {
                printf("Message %d deleted.\n", id);
                if (message_count > 0) {
                    message_count--;
                }
            } else {
                printf("Error: %s\n", recvmsg + 4);
            }
        } else {
            send_and_expect(sockfd, &lb, "QUIT", NULL, recvmsg, sizeof(recvmsg));
            printf("Logged out.\n");
            break;
        }

        if (send_and_expect(sockfd, &lb, "COUNT", "OK", recvmsg, sizeof(recvmsg)) == 0) {
            sscanf(recvmsg, "OK %d", &message_count);
        }
    }

    close(sockfd);
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc < 3) {
        perror("args in the format <ip> <port>");
        return 1;
    }
    const char *server_ip = argv[1];
    int portno = atoi(argv[2]);

    while (1) {
        printf("Connected to SimpleMail server.\n");
        printf("1. Send a mail\n2. Check my mailbox\n3. Quit\n");
        fflush(stdout);
        int choice = read_menu_choice(1, 3);

        if (choice == 1) {
            smtp2_send_mail(server_ip, portno);
        } else if (choice == 2) {
            smp_check_mailbox(server_ip, portno);
        } else {
            printf("Goodbye.\n");
            break;
        }
    }
    return 0;
}