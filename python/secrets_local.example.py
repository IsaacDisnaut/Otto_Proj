# ตัวอย่างค่าลับของ voice_client.py
# คัดลอกไฟล์นี้เป็น secrets_local.py (อยู่ใน .gitignore) แล้วใส่ค่าจริง

MQTT_BROKER_URL = "mqtts://xxxx.hivemq.cloud:8883"
MQTT_USERNAME = "USER"
MQTT_PASSWORD = "PASS"

# Azure Speech (TTS หลัก) — เว้นว่างไว้ถ้าจะไม่ใช้ Azure (จะใช้เว็บ / Edge แทน)
AZURE_KEY = ""
AZURE_REGION = "eastasia"
