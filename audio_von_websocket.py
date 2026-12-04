# server.py  — pip install websockets
import asyncio, json, pathlib, websockets, sys

MUSIC_DIR = pathlib.Path(sys.argv[0]).parent.resolve() / 'music'
PORT = 5000
CHUNK = 4096

async def handler(ws):
    print("[WS] client connected")
    files = sorted(MUSIC_DIR.glob("*.wav"))
    if not files:
        print('нет файлов')
        await ws.send(json.dumps({"type": "error", "msg": "no wav files"}))
        return
    track = files[0]
    print(f"[WS] streaming {track} ({track.stat().st_size} bytes)")

    await ws.send(json.dumps({"type": "start", "kind": "audio"}))
    with open(track, "rb") as f:
        while True:
            chunk = f.read(CHUNK)
            if not chunk:
                break
            await ws.send(chunk)
    await ws.send(json.dumps({"type": "end"}))
    print("[WS] done")

async def main():
    async with websockets.serve(handler, "192.168.0.177", PORT, max_size=None):
        print(f"[WS] listening on ws://192.168.0.177:{PORT}")
        await asyncio.Future()

asyncio.run(main())