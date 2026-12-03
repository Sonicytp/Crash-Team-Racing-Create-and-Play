# Create and Play content hub

The "cloud" behind the game's Custom Content screen: accounts, uploads, browsing by category,
downloads, pictures, racer names and lobby loadouts. One file, standard-library Python 3.9+.

```bat
python server\cnp_hub.py --port 8095 --name "My Create and Play Hub" --admin-token <secret>
```

- Data lives in `--data` (default `hub-data/`). Back it up to keep the content.
- It needs the port's `scripts/` folder beside `server/` (or `--scripts DIR`), because uploads are
  classified with the game's own rules (`scripts/cnp_classify.py`).
- For a public hub, put it behind HTTPS (for example Caddy: `hub.example.com { reverse_proxy 127.0.0.1:8095 }`).
- Executable patches are refused unless you pass `--allow-code` (see `docs/CREATE_AND_PLAY.md`).
- Moderation: `POST /api/v1/admin/hide/<id>` with the admin token. Reports are in the `reports` table.

The API is listed at the top of `cnp_hub.py`.
