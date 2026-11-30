#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "alerte.h"
#include "acquisition.h"
#include "affichage.h"
#include "buffer.h"
#include "capteur.h"
#include "donnees.h"
#include "filtrage.h"
#include "jitter.h"
#include "journal.h"
#include "temps.h"

#define PRIO_ACQUISITION 60
#define PRIO_FILTRAGE    50
#define PRIO_AFFICHAGE   40
#define PRIO_ALERTE 30

static volatile sig_atomic_t arret = 0;
static buffer_t tampon; /* buffer partage acquisition -> filtrage */

static void sur_signal(int sig) {
    (void)sig;
    arret = 1;
}

/* Commande vive (demonstration) : SIGUSR1 force T a 45 C, SIGUSR2 revient au mode normal.
   Le gestionnaire ne fait que poser un drapeau ; la boucle principale applique l'ordre. */
static volatile sig_atomic_t demande_chaud = -1;   /* -1 : rien, 1 : forcer, 0 : normal */

static void sur_signal_chaud(int sig) {
    demande_chaud = (sig == SIGUSR1) ? 1 : 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage : %s [--duree SECONDES] [--sortie fichier.csv] [--meteo fichier.csv]\n"
            "          [--force-chaud] [--sans-fifo] [--sans-mlockall]\n"
            "  --duree SECONDES    arret propre apres ce delai (0 ou absent : jusqu'a Ctrl+C)\n"
            "  --sortie fichier    fichier CSV du jitter (defaut : jitter.csv)\n"
            "  --force-chaud       force la temperature a 45 C pour tester l'alerte\n"
            "  --meteo fichier     fichier CSV meteo (defaut : mesures/meteo.csv)\n"
            "  --sans-fifo         tâches en ordonnancement normal (SCHED_OTHER), sans SCHED_FIFO\n"
            "  --sans-mlockall     ne verrouille pas la mémoire (pas de mlockall)\n"
            "  --help              affiche ce message\n",
            prog);
}

/* repere 8.2 : creation d'un thread en SCHED_FIFO */
static int creer_tache(pthread_t *th, void *(*fn)(void *), void *arg, int priorite ,int fifo) {
    pthread_attr_t attr;
    struct sched_param sp = { .sched_priority = fifo ? priorite : 0 };

    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr,  fifo ? SCHED_FIFO : SCHED_OTHER);
    pthread_attr_setschedparam(&attr, &sp);
    int r = pthread_create(th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return r; /* 0 si OK ; EPERM si FIFO sans  sudo */
}

int main(int argc, char **argv) {
    int duree = 0; /* 0 = jusqu'a Ctrl+C */
    const char *sortie = "jitter.csv";
    int chaud = 0;
    const char *meteo = "mesures/meteo.csv";
    int sans_fifo = 0;
    int sans_mlockall = 0;

    static const struct option longopts[] = {
        { "duree",       required_argument, NULL, 'd' },
        { "sortie",      required_argument, NULL, 's' },
        { "force-chaud", no_argument,       NULL, 'c' },
        { "meteo",       required_argument, NULL, 'm' },
        { "help",        no_argument,       NULL, 'h' },
        { "sans-fifo",     no_argument, NULL, 'f' },
        { "sans-mlockall", no_argument, NULL, 'l' },
        { 0, 0, 0, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "", longopts, NULL)) != -1) {
        switch (opt) {
        case 'd': {
            char *fin;
            long v = strtol(optarg, &fin, 10);
            if (*optarg == '\0' || *fin != '\0' || v < 0) {
                fprintf(stderr, "Erreur : --duree attend un nombre de secondes >= 0\n");
                usage(argv[0]);
                return 2;
            }
            duree = (int)v;
            break;
        }
        case 's': sortie = optarg; break;
        case 'm': meteo = optarg; break;
        case 'c': chaud = 1; break;
        case 'h': usage(argv[0]); return 0;
        case 'f': sans_fifo = 1; break;
        case 'l': sans_mlockall = 1; break;
        default:  usage(argv[0]); return 2;   /* option inconnue ou argument manquant */
        }
    }
    if (optind < argc) {
        fprintf(stderr, "Erreur : argument inattendu '%s'\n", argv[optind]);
        usage(argv[0]);
        return 2;
    }

    fprintf(stderr, "configuration : SCHED_FIFO=%s mlockall=%s\n",
            sans_fifo ? "non" : "oui", sans_mlockall ? "non" : "oui");
    struct sigaction sa = { .sa_handler = sur_signal };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    struct sigaction sc = { .sa_handler = sur_signal_chaud };
    sigemptyset(&sc.sa_mask);
    sigaction(SIGUSR1, &sc, NULL);   /* forcer T a 45 C */
    sigaction(SIGUSR2, &sc, NULL);   /* retour a la temperature normale */
    if (!sans_mlockall && mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
        fprintf(stderr, "mlockall : %s -> lancer avec sudo (verrouillage memoire impossible)\n",
                strerror(errno));
    if (chaud)
        capteur_forcer_temperature(45.0);   /* avant de creer les taches */
    jitter_init(sortie); /* avant de creer les taches */
    journal_init("journal.log");  /* avant de creer les taches */  
    affichage_enregistrer_meteo(meteo);               
    donnees_init();
    buffer_init(&tampon);
    filtrage_brancher(&tampon);
    
    struct { const char *nom; void *(*fn)(void *); void *arg; int prio; pthread_t th; int ok; } t[] = {
        { "acquisition", acquisition_tache, &tampon, PRIO_ACQUISITION, 0, 0 },
        { "filtrage",    filtrage_tache,    NULL, PRIO_FILTRAGE,    0, 0 },
        { "affichage",   affichage_tache,   NULL,    PRIO_AFFICHAGE,   0, 0 },
        { "alerte",      alerte_tache,      NULL,    PRIO_ALERTE,      0, 0 },
    };
    int n = (int)(sizeof t / sizeof t[0]);
    int erreur = 0;

    for (int i = 0; i < n; i++) {
        int r = creer_tache(&t[i].th, t[i].fn, t[i].arg, t[i].prio,!sans_fifo);
        if (r != 0) {
            fprintf(stderr, "Erreur : creation de la tache %s (priorite %d) : %s%s\n",
                    t[i].nom, t[i].prio, strerror(r),
                    r == EPERM ? " -> lancer avec sudo" : "");
            erreur = 1;
            break;
        }
        t[i].ok = 1;
    }

    if (!erreur) {
        struct timespec pas = { 0, 100000000L }; /* 100 ms */
        struct timespec fin, maintenant;

        /* Heure de fin ABSOLUE, calculee une seule fois : les retards de nanosleep
         * ne s'additionnent plus (meme principe que TIMER_ABSTIME dans les taches). */
        clock_gettime(CLOCK_MONOTONIC, &fin);
        ajouter_ns(&fin, (long)duree * 1000000000L);

        while (!arret) {
            if (duree != 0) {
                clock_gettime(CLOCK_MONOTONIC, &maintenant);
                if (diff_us(&maintenant, &fin) <= 0)   /* fin - maintenant <= 0 : c'est l'heure */
                    break;
            }
            int d = demande_chaud;
            if (d != -1) {
                demande_chaud = -1;
                capteur_forcer_temperature(d ? 45.0 : 0.0);
                fprintf(stderr, "commande-vive : temperature %s\n", d ? "forcee a 45 C" : "normale");
            }
            nanosleep(&pas, NULL);   /* dort ~100 ms, interrompu par Ctrl+C (arret passe a 1) */
        }
    }

    for (int i = 0; i < n; i++)
        if (t[i].ok) pthread_cancel(t[i].th);
    for (int i = 0; i < n; i++)
        if (t[i].ok) pthread_join(t[i].th, NULL);

    jitter_fermer();   /* APRES les join : plus aucune tache n'enregistre, on ecrit le CSV */
    affichage_fermer_meteo();
    journal_arreter();
    return erreur ? EXIT_FAILURE : EXIT_SUCCESS;
}
