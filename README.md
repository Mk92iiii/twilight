# SSBU Recomp

Recompilation PC de Super Smash Bros. Ultimate pour Windows. Le jeu est reconstruit sur ton PC à partir de **ta propre
copie** du jeu (.nsp) et de **tes propres clés** (prod.keys). Ce dépôt ne contient que le code du projet : aucun fichier
du jeu, aucune clé, aucun exécutable du jeu. Usage personnel uniquement. Ne partage jamais ton build, tes clés ni ton dump.

## Ce qu'il te faut

- Windows 10 ou 11 (64 bits) et une carte graphique compatible Vulkan
- Ton dump du jeu de base en version 1.0.0 (.nsp) et ton fichier prod.keys, tirés de ta Switch
- Environ 25 Go libres
- Un compte GitHub gratuit (pour récupérer le projet et ses mises à jour)

## Installation (une seule fois)

1. Ouvre PowerShell et installe Git et GitHub CLI :
   ```
   winget install -e --id Git.Git
   winget install -e --id GitHub.cli
   ```
2. Ferme et rouvre PowerShell, connecte-toi à GitHub, puis récupère le projet :
   ```
   gh auth login
   gh auth setup-git
   cd $HOME\Documents
   gh repo clone Mk92iiii/ssbu-recomp "SSBU RECOMP"
   ```
3. Dans le dossier `Documents\SSBU RECOMP`, double-clique sur **INSTALLER.cmd**. Il installe Python et le compilateur,
   compile le launcher et l'ouvre.
4. Dans le launcher, page **Installation** : choisis ton .nsp et ton prod.keys, puis lance l'installation. La première
   fois, compte une à plusieurs heures (tout le jeu est recompilé sur ton PC).
5. Page **Jouer** : bouton **Jouer**.

## Mises à jour

Quand une nouvelle version est publiée, le launcher affiche **Mise à jour disponible** sur la page d'accueil. Clique sur
**Mettre à jour** : le launcher se ferme, récupère le nouveau code, se recompile, se rouvre et refait seulement les
étapes de l'installation qui ont changé. Ferme le jeu avant de mettre à jour. En cas de problème, le détail est dans
`work\update.log`.

## Jouer en ligne entre amis

Page **En ligne** du launcher :

- **Pseudo** : le nom que les autres voient dans la liste des salons.
- **Ouvrir une room** : à faire chez *un seul* joueur, l'hôte. Ce PC devient le point de rendez-vous.
- **Rejoindre une room** : les autres entrent l'adresse de l'hôte (par exemple `100.64.0.7` ou `100.64.0.7:41414`).

Pour que les amis atteignent l'hôte par Internet, le plus simple est un VPN comme Tailscale, ZeroTier ou Radmin VPN.
Tout le monde l'installe, et on entre l'adresse VPN de l'hôte. L'autre option est de rediriger le port **41414 TCP**
sur la box de l'hôte, puis de donner son IP publique.

Dans le jeu : **Smash > Jeu local**. L'hôte crée un salon, les autres le rejoignent dans la liste des salons et l'hôte
accepte. Dans la salle d'attente, l'hôte lance le combat avec **L + R**.

Le netcode est celui du mode local d'origine (sans rollback). Ça marche mieux entre joueurs proches.
