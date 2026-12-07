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
logger = logging.getLogger("order-service")

app = FastAPI(
    title="Order Service",
    description="Order registry microservice fronted by L4 Gateway",
    version="1.0.0"
)

hostname = socket.gethostname()

@app.middleware("http")
async def log_requests(request: Request, call_next):
    logger.info(f"Order Service Request: {request.method} {request.url.path}")
    response = await call_next(request)
    logger.info(f"Order Service Response status: {response.status_code}")
    return response

@app.get("/")
async def index():
    return {
        "service": "Order Service",
        "port": settings.port,
        "hostname": hostname,
        "message": "Welcome to the Order Placement & Tracking Service!"
    }

@app.get("/health")
async def health():
    return JSONResponse(
        status_code=200,
        content={
            "status": "UP",
            "service": "Order Service",
            "hostname": hostname
        }
    )

@app.get("/orders")
async def get_orders():
    return {
        "service": "Order Service",
        "orders": [
            {"id": 101, "item": "High-Performance L4 Switch", "quantity": 2, "total_price": 4500.0, "status": "shipped"},
            {"id": 102, "item": "Edge Router Firewall", "quantity": 1, "total_price": 1850.0, "status": "processing"},
            {"id": 103, "item": "Fiber Transceiver Module", "quantity": 12, "total_price": 720.0, "status": "delivered"}
        ]
    }
