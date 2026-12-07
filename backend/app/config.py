from pydantic_settings import BaseSettings

class Settings(BaseSettings):
    service_name: str = "generic-service"
    port: int = 8000
    log_level: str = "INFO"

    class Config:
        env_prefix = "BACKEND_"  # Can load from BACKEND_SERVICE_NAME, etc.
        env_file = ".env"

settings = Settings()
