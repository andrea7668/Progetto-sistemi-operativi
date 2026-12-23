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
#include <sys/time.h>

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
const int  SHUTDOWN_TIMEOUT_SEC = 5;
volatile sig_atomic_t sigterm_received = 0;
int shutting_down = 0;
int sigkill_sent = 0;
struct timespec shutdown_deadline = {0, 0};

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

    printf("[%s] ", time_buf);
    vprintf(fmt, args);
    printf("\n");
    fflush(stdout);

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

void set_nonblock_cloexec(int fd){
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    flags = fcntl(fd, F_GETFD, 0);
    fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

void sigchld_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    char c = 'C';
    write(sig_pipe[1], &c, 1); // ignora errori (pipe piena)
    errno = saved_errno;
}

void sigterm_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    sigterm_received = 1;
    if (sig_pipe[1] >= 0) {
        char c = 'T';
        write(sig_pipe[1], &c, 1); // ignora errori (pipe piena)
    }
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
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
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
                if(shutting_down){
                    break;
                }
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
    for (i = 0; i < num_services; i++){
        if(!strcmp(services[i].name, nome)){
            return i;
        }
    }
    return -1;
}

int write_all(int fd, const char *buf, size_t len){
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
    if (line == NULL) {
        return -1;
    }

    line[strcspn(line, "\r\n")] = '\0';
    char *cmd = trim(line);
    char resp[256];

    if (*cmd == '\0') {
        return 0;
    }

    // Separa eventuale argomento: es. "start worker1" -> cmd="start", arg="worker1"
    char *space = strchr(cmd, ' '); //rimuove spazi
    char *arg = NULL;
    if (space != NULL) {
        *space = '\0';
        arg = trim(space + 1);
    }

    if(strcmp(cmd, "status") == 0){
        int i;
        char *stato="UNKNOWN";
        for(i=0;i<num_services;i++){

                if(services[i].state == STATE_RUNNING){
                    stato = "RUNNING";
                }else if(services[i].state == STATE_STOPPED){
                    stato = "STOPPED";
                }
                int len = snprintf(resp, sizeof(resp), "%s | PID=%d | %s | restarts=%d\n",
                                       services[i].name,
                                       (int)services[i].pid,
                                       stato,
                                       services[i].restarts);
                int rc = write_all(client_fd, resp, len);
                if(rc == 0){
                    continue;
                }else {
                    return -1;
                }
        }
    }else  if(strcmp(cmd, "start") == 0){
        if(arg == NULL || arg[0] == '\0'){
            const char *msg = "ERR sintassi: start <nome>\n";
            write_all(client_fd, msg, strlen(msg));
            return -1;
        }
        int idx = find_service(arg);
        if (idx < 0 || idx >= num_services) {
            snprintf(resp, sizeof(resp), "ERR servizio '%s' non trovato\n", arg);
            write_all(client_fd, resp, strlen(resp));
            return -1;
        }else if(services[idx].state == STATE_RUNNING){
            snprintf(resp, sizeof(resp), "servizio '%s' già in esecuzione\n", arg);
            write_all(client_fd, resp, strlen(resp));
            return -1;
        }else {
            services[idx].manual_stop = 0;
            services[idx].pending_restart = 0;
            int i = start_service(&services[idx]);
            if(i == 0){
                snprintf(resp, sizeof(resp), "servizio '%s' avviato\n", arg);
                write_all(client_fd, resp, strlen(resp));
            }else{
                snprintf(resp, sizeof(resp), "ERR servizio '%s' non avviato\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return -1;
            }
        }
    }else if(strcmp(cmd, "stop") == 0){
        if(arg == NULL || arg[0] == '\0'){
            return -1;
        }
        int idx = find_service(arg);
        if(idx == -1){
            snprintf(resp, sizeof(resp), "ERR servizio '%s'\n", arg);
            write_all(client_fd, resp, strlen(resp));
            return -1;
        }else if(services[idx].state == STATE_STOPPED){
            snprintf(resp, sizeof(resp), "ERR servizio '%s' già fermo\n", arg);
            write_all(client_fd, resp, strlen(resp));
            return -1;
        }else{
            services[idx].manual_stop = 1;
            services[idx].pending_restart = 0;
            if(kill(services[idx].pid , SIGTERM) == 0){
                snprintf(resp, sizeof(resp), "servizio '%s' eliminato\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return 0;
            }else if(errno == ESRCH){ //variabile dove salva gli errori(errno)
                snprintf(resp, sizeof(resp), "servizio '%s' sta terminando\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return 0;
            }else{
                services[idx].manual_stop = 0;
                snprintf(resp, sizeof(resp), "ERR impossibile fermare '%s'\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return -1;
            }
        }
    }else if(strcmp(cmd, "restart") == 0){
        if(arg == NULL || arg[0] == '\0'){
            return -1;
        }
        int idx = find_service(arg);
        if(idx == -1){
            snprintf(resp, sizeof(resp), "ERR servizio '%s'\n", arg);
            write_all(client_fd, resp, strlen(resp));
            return -1;
        }
        services[idx].manual_stop = 0;
        if(services[idx].state == STATE_RUNNING){
            services[idx].pending_restart = 1;
            if(kill(services[idx].pid , SIGTERM) == 0){
                snprintf(resp, sizeof(resp), "servizio '%s' restart richiesto\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return 0;
            }else if(errno == ESRCH){ //variabile dove salva gli errori(errno)
                snprintf(resp, sizeof(resp), "servizio '%s' sta terminando\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return 0;
            }else{
                services[idx].manual_stop = 0;
                services[idx].pending_restart = 0;
                snprintf(resp, sizeof(resp), "ERR impossibile fermare '%s'\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return -1;
            }
        }else if(services[idx].state == STATE_STOPPED){
            services[idx].pending_restart = 0;
            int p = start_service(&services[idx]);
            if(p == 0){
                snprintf(resp, sizeof(resp), "OK '%s'\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return 0;
            }else{
                snprintf(resp, sizeof(resp), "ERR '%s'\n", arg);
                write_all(client_fd, resp, strlen(resp));
                return -1;
            }
        }
    }else{
        snprintf(resp, sizeof(resp), "Err '%s' comando sconosciuto\n", cmd);
        write_all(client_fd, resp, strlen(resp));
        return -1;
    }

    return 0;
}

void handle_clients(){
    while(1){
        int fd = accept(listen_fd, NULL, NULL);
        if(fd < 0){
            if(errno==EINTR) continue;
            if(errno==EAGAIN || errno==EWOULDBLOCK) break;
            else{ perror("accept"); break;}
        }else{
            int flags = fcntl(fd, F_GETFD, 0);
            if (flags != -1) {
                fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
            }
            struct timeval tv;
            tv.tv_sec = 1;
            tv.tv_usec = 0;
            //timeout di lettura di 1 secondo
            if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
                perror("setsockopt");
            }
            char buff[256];
            ssize_t n = read(fd, buff, sizeof(buff)-1);
            if(n > 0){
                buff[n]='\0';
                process_command(fd, buff);
            }
            close(fd);
        }
    }
}

int count_running(){
    int count = 0;
    for(int i = 0; i < num_services; i++){
        if(services[i].state == STATE_RUNNING){
            count++;
        }
    }
    return count;
}

long long ms_until_deadline() {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ms = (shutdown_deadline.tv_sec - now.tv_sec) * 1000LL +
                   (shutdown_deadline.tv_nsec - now.tv_nsec) / 1000000LL;
    return ms < 0 ? 0 : ms;
}

void begin_shutdown(){
    if(shutting_down == 1){
        return;
    }
    shutting_down = 1;
    sigkill_sent = 0;
    log_message("[SHUTDOWN] Avvio shutdown ordinato (timeout %ds)", SHUTDOWN_TIMEOUT_SEC);

    clock_gettime(CLOCK_MONOTONIC, &shutdown_deadline);
    shutdown_deadline.tv_sec += SHUTDOWN_TIMEOUT_SEC;

    for(int i = 0; i < num_services; i++){
        if(services[i].state == STATE_RUNNING && services[i].pid > 0){
            services[i].manual_stop = 1;
            services[i].pending_restart = 0;
            if(kill(services[i].pid, SIGTERM) == 0){
                log_message("[SHUTDOWN] Inviato SIGTERM a %s (PID %d)", services[i].name, services[i].pid);
            }else if(errno != ESRCH){
                log_message("[ERRORE] kill(SIGTERM) a %s (PID %d) fallito: %s", services[i].name, services[i].pid, strerror(errno));
            }
        }
    }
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

    struct sigaction sc;
    memset(&sc, 0, sizeof(sc));

    sc.sa_handler = sigterm_handler;
    sigemptyset(&sc.sa_mask);
    sigaddset(&sc.sa_mask, SIGCHLD); // opzionale: maschera SIGCHLD durante il gestore
    sc.sa_flags = SA_RESTART;

    if(sigaction(SIGTERM, &sc, NULL) < 0){
        perror("sigaction");
        return 1;
    }

    if (sigaction(SIGINT, &sc, NULL) < 0) {
        perror("sigaction(SIGINT)");
        return 1;
    }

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

    if(listen_fd < 0){
        fprintf(stderr, "Impossibile creare le socket di ascolto! \n");
        return 1;
    }

    struct pollfd fd[2] = {0};
    fd[0].fd = sig_pipe[0];
    fd[0].events = POLLIN;
    fd[1].fd = listen_fd;
    fd[1].events = POLLIN;


    while(1){
        int timeout_ms = -1;
        if(!shutting_down){
            timeout_ms = -1;
        }else if(shutting_down && !sigkill_sent){
            timeout_ms = (int)ms_until_deadline();
        }else if(shutting_down && sigkill_sent){
            timeout_ms = 200;
        }

        int ret = poll(fd, 2, timeout_ms);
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
        if(sigterm_received){
            begin_shutdown();
        }
        if(fd[1].revents & POLLIN && !shutting_down){
            handle_clients();
        }
        if(shutting_down){
            if(count_running() == 0){
                break;
            }else if(!sigkill_sent && ms_until_deadline() <= 0){
                log_message("Deadline scaduta");
                for(int i = 0; i < num_services; i++){
                    if(services[i].state == STATE_RUNNING && services[i].pid > 0){
                        kill(services[i].pid, SIGKILL);
                        sigkill_sent = 1;
                    }
                }
            }
        }
    }
    log_message("uscita pulita");
    if(listen_fd >= 0){
        close(listen_fd);
    }
    unlink(SOCKET_PATH);
    if(sig_pipe[0] >= 0){
        close(sig_pipe[0]);
    }
    if(sig_pipe[1] >= 0){
        close(sig_pipe[1]);
    }
    if(log_file) fclose(log_file);
    return 0;
}
