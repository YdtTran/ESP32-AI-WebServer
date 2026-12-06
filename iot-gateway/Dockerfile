FROM python:3.11-slim
WORKDIR /app
COPY requirements.txt /app/requirements.txt
RUN pip install --no-cache-dir -r requirements.txt
COPY . /app/iot_gateway
ENV PYTHONPATH=/app PYTHONUNBUFFERED=1
EXPOSE 8090
CMD ["uvicorn", "iot_gateway.app:app", "--host", "0.0.0.0", "--port", "8090"]
