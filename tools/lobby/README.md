# Twilight lobby

Liste publique des rooms : un Cloudflare Worker et une base D1, sur l'offre gratuite. Seul le propriétaire du projet
la déploie ; les joueurs n'ont rien à faire, le launcher la lit.

    npx wrangler login
    npx wrangler d1 create twilight-lobby      # recopier database_id dans wrangler.toml
    npx wrangler d1 execute twilight-lobby --remote --file schema.sql
    npx wrangler deploy
