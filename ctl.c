#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/un.h>
#include <errno.h>
#include <sys/socket.h>

#define SOCKET_PATH "/tmp/supervisore.sock"
int main(int argc, char *argv[]){
    if(argc < 2 || argc > 3){
        fprintf(stderr, "errore argomenti\n");
        return 1;
    }
    char buff[256];
    int i=0;
    if(argc == 2){
        i = snprintf(buff, sizeof(buff), "%s\n", argv[1]);
    }else if(argc == 3){
        i = snprintf(buff, sizeof(buff), "%s %s\n", argv[1], argv[2]);
    }
    if(i >= sizeof(buff) || i < 0){
        return -1;
    }
    int sock_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if(sock_fd < 0){
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));

    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (connect(sock_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(sock_fd);
        return 1;
    }
    //invia il comando
    int len = strlen(buff);
    int sent = 0;
    while (sent < len) {
        ssize_t n = write(sock_fd, buff + sent, len-sent);
        if (n > 0){
                sent += (size_t)n;
        }else if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("write");
            close(sock_fd);
            return 1;
        }
    }
    //legge la risposta
    char resp[512];
    while(1){
        ssize_t n = read(sock_fd, resp, sizeof(resp)-1);
        if(n == 0){
            break;
        }else if(n > 0){
            if(write(STDOUT_FILENO, resp, n) < 0){
                perror("write");
                close(sock_fd);
                return 1;
            }
        }else if(n < 0){
            if(errno == EINTR){
                continue;
            }else{
                perror("read");
                close(sock_fd);
                return 1;
            }
        }
    }

    close(sock_fd);
    return 0;
}
