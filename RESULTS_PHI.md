# Lancements PHI

## Séquentiel

On lance en séquentiel simplement.

```bash
ajunod@phi-2:~/tsp$ time ./tsp_par dj38.tsp 16 1 1 direct
direct:   {3226: 0, 1, 3, 2, 4, 5, 6, 7, 8, 10, 11, 15, 12, 14, 13, 9, 0} t:239.009
RESULT mode=direct threads=1 cutoff=0 cities=16 time=239.009 dist=3226 pin=0
```

A 16 villes trop rapide donc on augmente à 17 pour essayer de viser 10-15 min.

```bash
ajunod@phi-2:~/tsp$ time ./tsp_par dj38.tsp 17 1 1 direct
direct:   {3249: 0, 1, 3, 2, 4, 5, 6, 7, 8, 11, 10, 16, 15, 12, 14, 13, 9, 0} t:1186.15
RESULT mode=direct threads=1 cutoff=0 cities=17 time=1186.15 dist=3249 pin=0
```

C'est plus long que 10 à 15 mais on fait avec ca pour le moment peut être qu'il faudra changer les villes pour se rapprocher du temps voulu.

## Cutoff

Pour trouver le cutoff on regarde le temps moyen pour arriver aux cutoff et on skip la partie séquentielle.

```bash
ajunod@phi-2:~/tsp$ sh -c 'for c in 8 9 10 11 12 13; do for r in 1 2 3; do ./tsp_par dj38.tsp 17 256 $c steal noref | grep RESULT; done; done'
RESULT mode=steal threads=256 cutoff=8 cities=17 time=12.1648 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=8 cities=17 time=13.3188 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=8 cities=17 time=13.9213 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=9 cities=17 time=13.0023 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=9 cities=17 time=12.4392 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=9 cities=17 time=12.7574 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=10 cities=17 time=12.9975 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=10 cities=17 time=11.8472 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=10 cities=17 time=12.2417 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=11 cities=17 time=14.6364 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=11 cities=17 time=12.292 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=11 cities=17 time=12.3697 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=12 cities=17 time=18.5579 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=12 cities=17 time=19.8416 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=12 cities=17 time=18.9625 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=13 cities=17 time=49.1176 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=13 cities=17 time=48.1277 dist=3249 pin=1
RESULT mode=steal threads=256 cutoff=13 cities=17 time=51.4453 dist=3249 pin=1
```

## Parrallel sur PHI

On peut les retrouver dans le dossier test-impl/results