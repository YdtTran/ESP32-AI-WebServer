"""FastAPI server for the standalone Local IoT Gateway (T08, T10, T14, T15)."""

from contextlib import asynccontextmanager
import os
from pathlib import Path
from typing import Literal, Union

from fastapi import FastAPI, HTTPException
from fastapi.responses import FileResponse, HTMLResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel, Field

from .core import LocalIoTGateway, parse_bool_cmd

APP_DIR = Path(__file__).resolve().parent
STATIC_DIR = APP_DIR / "static"
DATA_DIR = Path(os.getenv("GATEWAY_DATA_DIR", "/data"))
OTA_PACKAGES_DIR = Path(os.getenv("OTA_PACKAGES_DIR", str(APP_DIR / "ota_packages")))
CONFIG_PATH = Path(os.getenv("GATEWAY_CONFIG_PATH", str(APP_DIR / "devices.json")))

gateway_instance: LocalIoTGateway | None = None


@asynccontextmanager
async def lifespan(app: FastAPI):
    global gateway_instance
    gateway_instance = LocalIoTGateway(
        config_path=CONFIG_PATH,
        data_dir=DATA_DIR,
        ota_packages_dir=OTA_PACKAGES_DIR,
        host_ip=os.getenv("HOST_IP", ""),
        ui_port=int(os.getenv("GATEWAY_UI_PORT", "8090")),
        mqtt_host=os.getenv("MQTT_HOST", "iot-mosquitto"),
        mqtt_port=int(os.getenv("MQTT_PORT", "1883")),
        mqtt_user=os.getenv("MQTT_USERNAME", ""),
        mqtt_pass=os.getenv("MQTT_PASSWORD", ""),
        tb_host=os.getenv("THINGSBOARD_HOST", ""),
        tb_api_key=os.getenv("THINGSBOARD_API_KEY", ""),
        tb_gateway_token=os.getenv("TB_GATEWAY_TOKEN", ""),
        tb_mqtt_port=int(os.getenv("TB_MQTT_PORT", "1883")),
        connect_clients=True,
    )
    try:
        yield
    finally:
        if gateway_instance:
            gateway_instance.stop()


app = FastAPI(title="PC Local IoT Gateway", lifespan=lifespan)
if STATIC_DIR.exists():
    app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")


def _gw() -> LocalIoTGateway:
    if gateway_instance is None:
        raise HTTPException(status_code=503, detail="Gateway not initialized")
    return gateway_instance


class ControlRequest(BaseModel):
    topic: str
    relay: int = Field(ge=1, le=4, default=1)
    state: Union[bool, str, int]


class OtaAssignRequest(BaseModel):
    topic: str
    title: str = "tasmota32s3-gateway"
    version: str


@app.get("/", response_class=HTMLResponse)
def index():
    index_file = STATIC_DIR / "index.html"
    if not index_file.exists():
        raise HTTPException(status_code=404, detail="Dashboard UI not found")
    return HTMLResponse(index_file.read_text(encoding="utf-8"))


@app.get("/health")
def health():
    snap = _gw().get_snapshot()
    return {"status": "ok", "connections": snap["connections"], "uptime_s": snap["uptime_s"]}


@app.get("/api/state")
def get_state():
    return _gw().get_snapshot()


@app.post("/api/control")
def post_control(req: ControlRequest):
    cmd = parse_bool_cmd(req.state)
    if not cmd:
        raise HTTPException(status_code=400, detail="Invalid relay state")
    res = _gw().send_relay_command(req.topic, req.relay, cmd, source="LOCAL_UI")
    if not res.get("ok"):
        raise HTTPException(status_code=502, detail=res.get("error", "Control failed"))
    return res


@app.post("/api/ota/assign")
def post_ota_assign(req: OtaAssignRequest):
    res = _gw().trigger_ota_via_coreiot_or_local(req.topic, req.title, req.version)
    if not res.get("ok"):
        raise HTTPException(status_code=400, detail=res.get("error", "OTA trigger failed"))
    return res


@app.get("/ota/{filename}")
def serve_ota_binary(filename: str):
    safe_name = Path(filename).name
    if not safe_name.endswith(".bin"):
        raise HTTPException(status_code=400, detail="Invalid OTA filename")
    gw = _gw()
    for base_dir in (gw.ota_cache_dir, gw.ota_packages_dir):
        candidate = base_dir / safe_name
        if candidate.is_file():
            # FileResponse sets explicit Content-Length required by ESP32 HTTPUpdate
            return FileResponse(path=str(candidate), media_type="application/octet-stream", filename=safe_name)
    raise HTTPException(status_code=404, detail="OTA binary not found")
