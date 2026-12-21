#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>

int main(int argc, char *argv[]){
    //Controllo argomenti
    if(argc < 3) {
        fprintf(stderr, "Uso: %s <modalità> <secondi>\n", argv[0]);
        return 1;
    }
    //Modalità
    const char *mode = argv[1];

    //Durata
    int duration = atoi(argv[2]);
    if(duration < 0) duration=0;

    printf("[test_svc] Modalità: %s, attendo %d secondi...\n", mode, duration);
    fflush(stdout);

    sleep(duration);

    //Comportamento finale
    if (strcmp(mode, "ok") == 0) {
           return 0;
    } else if (strcmp(mode, "err") == 0) {
           return 1;
    } else if (strcmp(mode, "crash") == 0) {
           abort(); // genera SIGABRT
           // oppure: raise(SIGSEGV);
    } else {
           fprintf(stderr, "Modalità sconosciuta: %s\n", mode);
           return 2;
    }
}
