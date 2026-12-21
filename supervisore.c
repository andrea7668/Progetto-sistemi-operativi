#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <time.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/un.h>

#define MAX_SERVICES 64 // Numero massimo di servizi

#define SOCKET_PATH "/tmp/supervisore.sock"
int listen_fd = -1; //convenzione molto comune in C per indicare il file descriptor della socket di ascolto

typedef enum{
    POLICY_ALWAYS,   // = 0
    POLICY_ON_ERROR, // = 1
    POLICY_NEVER     // = 2
}Policy;

typedef enum{
    STATE_STOPPED,   // = 0
    STATE_RUNNING    // = 1
}ServiceState;

struct Service {
    char name[64];
    char *argv[32]; // Array di puntatori agli argomenti del servizio
    Policy policy;
    ServiceState state;
    pid_t pid;
    int restarts; // Numero di riavvii del servizio
    int manual_stop; // 0=default, 1=stop manuale richiesto
    int pending_restart; // 0=default, 1=restart richiesto
};

struct Service services[MAX_SERVICES];
int num_services = 0;

FILE *log_file = NULL;

int sig_pipe[2] = {-1, -1}; // [0]=read, [1]=write

int log_message(const char *fmt, ...){
    time_t now = time(NULL);
    struct tm tm_local;
    char time_buf[64];

    if(localtime_r(&now, &tm_local) == NULL){
        perror("localtime_r");
        return -1;
    }

    if(strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &tm_local) == 0){
        fprintf(stderr, "strftime: buffer troppo piccolo o formato non valido\n");
        return -1;
    }

    va_list args;
    va_list args_copy;
    va_start(args, fmt);
    va_copy(args_copy, args);

    if(log_file){
        fprintf(log_file, "[%s] ", time_buf);
        vfprintf(log_file, fmt, args_copy);
        fprintf(log_file, "\n");
        fflush(log_file);
    }

    va_end(args_copy);
    va_end(args);
    return 0;
}

void set_nonblock_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    flags = fcntl(fd, F_GETFD, 0);
    fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

void sigchld_handler(int sig) {
    int saved_errno = errno;
    char c = 'C';
    write(sig_pipe[1], &c, 1); // ignora errori (pipe piena)
    errno = saved_errno;
}

int start_service(struct Service *s){
    if(s == NULL || s->state == STATE_RUNNING ){
        return -1;
    }
    if(s->argv[0] == NULL) {
            return -1;
        }

    fflush(NULL); //serve a pulire il buffer
    pid_t pid = fork();

    if (pid < 0) {
        perror("fork");
        return -1;
    }else if(pid == 0){  //nel figlio
        signal(SIGCHLD, SIG_DFL);
        signal(SIGPIPE, SIG_DFL); // Ripristina SIGPIPE a default
        execvp(s->argv[0], s->argv);
        perror("execvp failed");
        _exit(127);
    }else {  //padre (pid > 0)
        s->pid = pid;
        s->state = STATE_RUNNING;
        log_message("[AVVIO] %s (PID %d)", s->name, pid);
        return 0;
    }

    return 0;
}

void reap_children() {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < num_services; ++i) {
            if (services[i].pid == pid) {
                // Log uscita
                if (WIFEXITED(status)) {
                    int code = WEXITSTATUS(status);
                    log_message("[USCITA] %s (PID %d) exited with code %d", services[i].name, pid, code);
                } else if (WIFSIGNALED(status)) {
                    int sig = WTERMSIG(status);
                    log_message("[USCITA] %s (PID %d) killed by signal %d", services[i].name, pid, sig);
                }
                // Reset stato
                services[i].pid = -1;
                services[i].state = STATE_STOPPED;
                // Policy di riavvio
                // Priorità: restart manuale -> stop manuale -> policy automatica
                int errore = (WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0));
                if (services[i].pending_restart) {
                    services[i].pending_restart = 0;
                    services[i].manual_stop = 0;
                    if (start_service(&services[i]) == 0) {
                        services[i].restarts++;
                    }
                } else if (services[i].manual_stop) {
                    services[i].manual_stop = 0;
                    // Stop manuale richiesto: non riavviare
                } else if (services[i].policy == POLICY_ALWAYS ||
                           (services[i].policy == POLICY_ON_ERROR && errore)) {
                    if (start_service(&services[i]) == 0) {
                        services[i].restarts++;
                    }
                }
                break;
            }
        }
    }
}

char *trim(char *s) {
    if (s == NULL) return NULL;
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (*s == '\0') {
        return s;
    }
    char *end = s + strlen(s) - 1;
    while (end > s && (*end == ' ' || *end == '\t' || *end == '\r')) {
        end--;
    }
    *(end + 1) = '\0';
    return s;
}

int load_config(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) {
        perror("Failed to open config file");
        return -1;
    }
    char buff[512]; // Buffer per leggere le righe del file
    while (fgets(buff, sizeof(buff), file) != NULL) { // Legge una riga dal file di configurazione
        buff[strcspn(buff, "\n")] = '\0';

        if (buff[0] == '\0') {
            continue;
        }

        /* Qui fai il parsing della riga */
        char *token = strtok(buff, "|");
        if(token == NULL) continue;
        token = trim(token);
        strncpy(services[num_services].name, token, sizeof(services[num_services].name) - 1);
        services[num_services].name[sizeof(services[num_services].name) - 1] = '\0';

        //POLICY
        token = strtok(NULL, "|");
        if(token!=NULL){
            token = trim(token);
            if (strcmp(token, "always") == 0) {
                   services[num_services].policy = POLICY_ALWAYS;
            } else if (strcmp(token, "on-error") == 0) {
                   services[num_services].policy = POLICY_ON_ERROR;
            } else {
                   services[num_services].policy = POLICY_NEVER;
            }
        }else{
             services[num_services].policy = POLICY_NEVER; // Default
        }

        //ARGOMENTI
        token=strtok(NULL, "|");
        int argc=0;
        if (token != NULL && strlen(token) > 0) {
            char *arg = strtok(token, " ");
            while (arg != NULL && argc < 31) {
                services[num_services].argv[argc] = strdup(arg);
                argc++;
                arg = strtok(NULL, " ");
            }
        }
        services[num_services].argv[argc] = NULL; // Terminatore per exec

        services[num_services].state = STATE_STOPPED;
        services[num_services].pid = -1;
        services[num_services].restarts = 0;
        services[num_services].manual_stop = 0;
        services[num_services].pending_restart = 0;
        num_services++;
    }

    if (ferror(file)) {
        perror("Error reading config file");
        fclose(file);
        return -1;
    }

    fclose(file);
    return 0;
}

int setup_socket(){
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if(fd < 0){
        perror("socket");
        return -1;
    }

    set_nonblock_cloexec(fd);

    // Rimuovi eventuale file socket precedente
    unlink(SOCKET_PATH);

    // Prepara l'indirizzo
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);

    //Bind
    if(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0){
        perror("bind");
        close(fd);
        return -1;
    }

    //Listen
    if(listen(fd, 8) < 0){
        perror("listen");
        close(fd);
        return -1;
    }

    return fd;
}

int find_service(char *nome){
    int i;
    for (i = 0; i < num_services - 1; i++){
        if(!strcmp(services[i].name, nome)){
            return -1;
        }
    }
    return i;
}

int write_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EPIPE || errno == ECONNRESET) {
                return -1;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        sent += (size_t)n;
    }

    return 0;
}

int process_command(int client_fd, char *line){
    line[strcspn(line, "\r\n")] = '\0';
    char *cmd = trim(line);

    return 0;
}

int main(int argc, char *argv[]){
    if (argc < 2){
        fprintf(stderr, "Uso: %s <percorso_config>\n", argv[0]);
        return 1;
    }
    signal(SIGPIPE,SIG_IGN);
    // oppure, se preferisci sigaction:
    // struct sigaction sa_pipe = {0};
    // sa_pipe.sa_handler = SIG_IGN;
    // sigaction(SIGPIPE, &sa_pipe, NULL);

    // Apri file di log
    log_file = fopen("supervisore.log", "a");
    if (log_file) {
        int log_fd = fileno(log_file);
        fcntl(log_fd, F_SETFD, fcntl(log_fd, F_GETFD) | FD_CLOEXEC);
    } else {
        fprintf(stderr, "Impossibile aprire il file di log!\n");
    }

    const char *config_path = argv[1];

    if (load_config(config_path) != 0) {
        fprintf(stderr, "Errore nel caricamento della configurazione: %s\n", config_path);
        return 1;
    }

    if(pipe(sig_pipe) < 0){
        perror("pipe");
        return 1;
    }

    set_nonblock_cloexec(sig_pipe[0]);
    set_nonblock_cloexec(sig_pipe[1]);

    struct sigaction sa = {0};
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGTERM);

    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;

    if(sigaction(SIGCHLD, &sa, NULL) < 0){
        perror("sigaction");
        return 1;
    }

    for (int i = 0; i < num_services; i++) {
        if(start_service(&services[i]) < 0){
            fprintf(stderr, "Errore nell'avvio del servizio '%s'\n", services[i].name);
        }
    }

    listen_fd = setup_socket();
    
    struct pollfd fd[2] = {0};
    fd[0].fd = sig_pipe[0];
    fd[0].events = POLLIN;
    fd[1].fd = listen_fd;
    fd[1].events = POLLIN;

    if(listen_fd < 0){
        fprintf(stderr, "Impossibile creare le socket di ascolto! \n");
        return 1;
    }

    while(1){
        int ret = poll(fd, 2, -1);
        if(ret < 0){
           if(errno == EINTR) {
              continue;
           }
           perror("poll");
           return 1;
        }

        if(fd[0].revents & POLLIN){
          char buf[64];
          while (read(fd[0].fd, buf, sizeof(buf)) > 0) {}
             reap_children();
        }
    }
    if(log_file) fclose(log_file);
    return 0;
}
