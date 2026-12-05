"""DeviceClient behaviour against a fake aiohttp device (error mapping, ack verification)."""

import json

import pytest
from aiohttp import web

from custom_components.obd2_vehicle.device_client import (
    DeviceAuthError,
    DeviceClient,
    DeviceError,
    DeviceIncompatible,
    DeviceRejected,
    DeviceUnreachable,
)
from custom_components.obd2_vehicle.pid_translate import body_crc32, serialize

CFG = {"schema_version": 1, "vehicle": {}, "pids": [{"id": "A"}]}


@pytest.fixture
async def fake(socket_enabled, aiohttp_client):
    state = {"info": {"ok": True, "device_id": "obd2-x", "api_version": 1, "schema_version": 1}, "post": None}

    async def info(request):
        return web.json_response(state["info"])

    async def config(request):
        body = await request.read()
        if state["post"]:
            return state["post"](request, body)
        return web.json_response(
            {
                "ok": True,
                "received_bytes": len(body),
                "body_crc32": body_crc32(body),
                "persisted": not request.query.get("dry_run"),
            }
        )

    async def secured(request):
        return web.json_response({"ok": False, "error": {"code": "E_AUTH", "message": "no"}}, status=401)

    app = web.Application()
    app.router.add_get("/api/v1/info", info)
    app.router.add_post("/api/v1/config", config)
    app.router.add_get("/api/v1/status", secured)
    client = await aiohttp_client(app)
    return client, state


def mk(fake_client, **kw):
    c, _ = fake_client
    return DeviceClient(c.session, "127.0.0.1", c.port, **kw)


async def test_get_info_and_version_check(fake):
    assert (await mk(fake).get_info())["device_id"] == "obd2-x"
    fake[1]["info"]["api_version"] = 2
    with pytest.raises(DeviceIncompatible):
        await mk(fake).get_info()
    fake[1]["info"].update(api_version=1, device_id="")
    with pytest.raises(DeviceError):
        await mk(fake).get_info()


async def test_auth_error_is_distinct(fake):
    with pytest.raises(DeviceAuthError):
        await mk(fake).get_status()


async def test_unreachable(socket_enabled, aiohttp_client):
    app = web.Application()
    client = await aiohttp_client(app)
    c = DeviceClient(client.session, "127.0.0.1", 1)  # nothing listens on port 1
    with pytest.raises(DeviceUnreachable):
        await c.get_info()


async def test_push_verifies_crc_and_persistence(fake):
    ack = await mk(fake).push_config(CFG)
    assert ack["persisted"] is True and ack["received_bytes"] == len(serialize(CFG))
    dry = await mk(fake).push_config(CFG, dry_run=True)
    assert dry["persisted"] is False


async def test_push_detects_corrupted_transmission(fake):
    fake[1]["post"] = lambda r, body: web.json_response(
        {"ok": True, "received_bytes": len(body), "body_crc32": "deadbeef", "persisted": True}
    )
    with pytest.raises(DeviceRejected) as e:
        await mk(fake).push_config(CFG)
    assert e.value.code == "E_ACK"


async def test_push_requires_persistence_confirmation(fake):
    fake[1]["post"] = lambda r, body: web.json_response(
        {"ok": True, "received_bytes": len(body), "body_crc32": body_crc32(body), "persisted": False}
    )
    with pytest.raises(DeviceRejected) as e:
        await mk(fake).push_config(CFG)
    assert e.value.code == "E_STORAGE"


async def test_device_validation_errors_are_surfaced(fake):
    fake[1]["post"] = lambda r, b: web.json_response(
        {
            "ok": False,
            "error": {"code": "E_FORBIDDEN_SERVICE", "message": "nope"},
            "errors": [{"code": "E_FORBIDDEN_SERVICE", "path": "pids[0].service", "message": "bad"}],
        },
        status=422,
    )
    with pytest.raises(DeviceRejected) as e:
        await mk(fake).push_config(CFG)
    assert e.value.code == "E_FORBIDDEN_SERVICE" and e.value.status == 422
    assert e.value.details[0]["path"] == "pids[0].service"


async def test_client_side_limits(fake):
    with pytest.raises(DeviceRejected) as e:
        await mk(fake).push_config({"pids": [{}] * 201})
    assert e.value.code == "E_TOO_LARGE"
    with pytest.raises(DeviceRejected):
        await mk(fake).push_config({"pids": [], "blob": "x" * 70000})


async def test_non_json_response(fake):
    fake[1]["post"] = lambda r, b: web.Response(text="<html>", status=200)
    with pytest.raises(DeviceError):
        await mk(fake).push_config(CFG)
    fake[1]["post"] = lambda r, b: web.json_response(json.loads("[1]"))
    with pytest.raises(DeviceError):
        await mk(fake).push_config(CFG)
