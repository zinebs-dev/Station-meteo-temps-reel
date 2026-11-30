#!/usr/bin/env python3
"""Tableau de bord web pour ./station (bibliotheque standard uniquement).
Usage : sudo python3 scripts/dashboard.py [port]   puis ouvrir http://localhost:8080
Le serveur n'ecoute que sur 127.0.0.1 : il lance un programme, ne l'exposez pas."""
import csv, json, os, queue, re, signal, subprocess, sys, tempfile, threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

RACINE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PERIODES_US = {"acquisition": 100000, "filtrage": 200000, "affichage": 1000000}
MESURE = re.compile(r"^\[([\d:.]+)\] T=(-?[\d.]+) C\s+H=(-?[\d.]+) %\s+P=(-?[\d.]+) hPa")
ALERTE = re.compile(r"ALERTE : temperature (-?[\d.]+) C")
DOSSIER = tempfile.mkdtemp(prefix="station_dashboard_")
os.chmod(DOSSIER, 0o755)  # lisible par l utilisateur apres un run lance avec sudo
etat = {"proc": None, "histo": [], "clients": [], "live": False}
verrou = threading.Lock()

def diffuser(ev):
    with verrou:
        etat["histo"].append(ev)
        del etat["histo"][:-800]
        for q in etat["clients"]:
            q.put(ev)

def percentile(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(round(p / 100 * (len(v) - 1))))]

def statistiques(fichier):
    ecarts = {}
    with open(fichier) as f:
        for l in csv.DictReader(f):
            ecarts.setdefault(l["tache"], []).append(float(l["ecart_us"]))
    res = []
    for t, d in PERIODES_US.items():
        v = ecarts.get(t, [])
        if v:
            r = sum(1 for x in v if x > d)
            res.append({"tache": t, "n": len(v), "p50": percentile(v, 50) / 1000,
                        "p99": percentile(v, 99) / 1000, "p999": percentile(v, 99.9) / 1000,
                        "max": max(v) / 1000, "echeance": d / 1000, "ratees": r,
                        "pct": 100.0 * r / len(v)})
    return res

def lancer(opts):
    with verrou:
        if etat["proc"] and etat["proc"].poll() is None:
            return "Un run est deja en cours."
        etat["histo"] = []
    duree = max(5, min(int(opts.get("duree", 60)), 3600))
    jit = os.path.join(DOSSIER, "jitter.csv")
    cmd = [os.path.join(RACINE, "station"), "--duree", str(duree), "--sortie", jit,
           "--meteo", os.path.join(DOSSIER, "meteo.csv")]
    for cle, option in (("force_chaud", "--force-chaud"), ("sans_fifo", "--sans-fifo"),
                        ("sans_mlockall", "--sans-mlockall")):
        if opts.get(cle):
            cmd.append(option)
    if os.path.exists(jit):
        os.remove(jit)
    with open(cmd[0], "rb") as f:   # le binaire accepte-t-il la commande vive (SIGUSR1/SIGUSR2) ?
        etat["live"] = b"commande-vive" in f.read()
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         text=True, bufsize=1, cwd=DOSSIER)
    etat["proc"] = p
    diffuser({"type": "debut", "live": etat["live"], "commande": "./station " + " ".join(cmd[1:])})

    def lire(flux):
        for ligne in flux:
            ligne = ligne.rstrip("\n")
            m = MESURE.match(ligne)
            if m:
                diffuser({"type": "mesure", "heure": m.group(1), "T": float(m.group(2)),
                          "H": float(m.group(3)), "P": float(m.group(4))})
            else:
                a = ALERTE.search(ligne)
                diffuser({"type": "alerte" if a else "ligne", "texte": ligne})

    fils = [threading.Thread(target=lire, args=(p.stdout,), daemon=True),
            threading.Thread(target=lire, args=(p.stderr,), daemon=True)]
    for t in fils:
        t.start()

    def fin():
        for t in fils:
            t.join()
        code = p.wait()
        stats = statistiques(jit) if os.path.exists(jit) else []
        try:
            with open(os.path.join(DOSSIER, "journal.log")) as f:
                journal = f.read().splitlines()[-30:]
        except OSError:
            journal = []
        diffuser({"type": "fin", "code": code, "stats": stats, "journal": journal})

    threading.Thread(target=fin, daemon=True).start()
    return None

class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def envoyer(self, code, type_, corps):
        self.send_response(code)
        self.send_header("Content-Type", type_)
        self.send_header("Content-Length", str(len(corps)))
        self.end_headers()
        self.wfile.write(corps)

    def do_GET(self):
        if self.path == "/":
            with open(os.path.join(RACINE, "demo", "dashboard.html"), "rb") as f:
                self.envoyer(200, "text/html; charset=utf-8", f.read())
        elif self.path == "/events":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            q = queue.Queue()
            with verrou:
                for ev in etat["histo"]:
                    q.put(ev)
                etat["clients"].append(q)
            try:
                while True:
                    try:
                        self.wfile.write(("data: " + json.dumps(q.get(timeout=10)) + "\n\n").encode())
                    except queue.Empty:
                        self.wfile.write(b": ping\n\n")
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                pass
            finally:
                with verrou:
                    etat["clients"].remove(q)
        else:
            self.envoyer(404, "text/plain", b"introuvable")

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        try:
            corps = json.loads(self.rfile.read(n) or b"{}")
        except ValueError:
            corps = {}
        err = None
        if self.path == "/start":
            err = lancer(corps)
        elif self.path == "/chaud":
            p = etat["proc"]
            if not (p and p.poll() is None):
                err = "Aucun run en cours."
            elif not etat["live"]:
                err = "Ce binaire n'a pas la commande vive : recompilez (make)."
            else:
                os.kill(p.pid, signal.SIGUSR1 if corps.get("actif") else signal.SIGUSR2)
        elif self.path == "/stop":
            p = etat["proc"]
            if p and p.poll() is None:
                p.terminate()
        self.envoyer(200, "application/json", json.dumps({"ok": err is None, "erreur": err}).encode())

if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8080
    if not os.path.exists(os.path.join(RACINE, "station")):
        sys.exit("Compilez d'abord le programme : make")
    print("Tableau de bord : http://localhost:%d  (Ctrl+C pour arreter)" % port)
    try:
        ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()
    except KeyboardInterrupt:
        if etat["proc"] and etat["proc"].poll() is None:
            etat["proc"].terminate()