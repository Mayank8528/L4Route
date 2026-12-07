import logging
import sys
import socket
from fastapi import FastAPI, Request
from fastapi.responses import JSONResponse
from app.config import settings

# Setup logging
logging.basicConfig(
    level=settings.log_level.upper(),
    format="%(asctime)s | %(levelname)s | %(name)s | %(message)s",
    handlers=[logging.StreamHandler(sys.stdout)]
)
logger = logging.getLogger("user-service")

app = FastAPI(
    title="User Service",
    description="User database microservice fronted by L4 Gateway",
    version="1.0.0"
)

hostname = socket.gethostname()

@app.middleware("http")
async def log_requests(request: Request, call_next):
    logger.info(f"User Service Request: {request.method} {request.url.path}")
    response = await call_next(request)
    logger.info(f"User Service Response status: {response.status_code}")
    return response

@app.get("/")
async def index():
    return {
        "service": "User Service",
        "port": settings.port,
        "hostname": hostname,
        "message": "Welcome to the User Management Service!"
    }

@app.get("/health")
async def health():
    return JSONResponse(
        status_code=200,
        content={
            "status": "UP",
            "service": "User Service",
            "hostname": hostname
        }
    )

@app.get("/users")
async def get_users():
    return {
        "service": "User Service",
        "users": [
            {"id": 1, "username": "alice_db", "email": "alice@example.com", "role": "admin"},
            {"id": 2, "username": "bob_secure", "email": "bob@example.com", "role": "user"},
            {"id": 3, "username": "charlie_dev", "email": "charlie@example.com", "role": "user"}
        ]
    }
