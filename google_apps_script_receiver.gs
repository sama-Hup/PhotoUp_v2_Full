/**
 * Google Apps Script Receiver สำหรับรับไฟล์รูปจาก Photo Up (Nintendo Switch)
 * วิธีตั้งค่า (ทำครั้งเดียว):
 * 1. เข้า https://script.google.com -> สร้างโปรเจกต์ใหม่ -> วางโค้ดนี้
 * 2. แก้ค่า FOLDER_ID ด้านล่างให้เป็น ID ของโฟลเดอร์ Google Drive ปลายทาง
 *    (ดูจากลิงก์โฟลเดอร์: https://drive.google.com/drive/folders/<<<ตรงนี้คือ FOLDER_ID>>>)
 * 3. กด Deploy -> New deployment -> เลือกชนิดเป็น Web app
 *    - Execute as: Me
 *    - Who has access: Anyone
 * 4. กด Deploy -> อนุญาตสิทธิ์ -> ก๊อปปี้ Web app URL (https://script.google.com/macros/s/.../exec)
 * 5. นำ URL ไปใส่ในเมนู SET (Settings) ในแอป Photo Up หรือแก้ในไฟล์ sdmc:/switch/PhotoUp/settings.ini
 */
function doPost(e) {
  try {
    var FOLDER_ID = 'PUT_YOUR_GOOGLE_DRIVE_FOLDER_ID_HERE';
    var filename = (e.parameter && e.parameter.filename)
      ? e.parameter.filename
      : ('NXPhoto_' + new Date().getTime() + '.jpg');

    var lower = filename.toLowerCase();
    var mime = 'image/jpeg';
    if (lower.endsWith('.png')) mime = 'image/png';
    else if (lower.endsWith('.webp')) mime = 'image/webp';
    else if (lower.endsWith('.bmp')) mime = 'image/bmp';

    var b64 = e.postData ? e.postData.contents : '';
    var bytes = Utilities.base64Decode(b64);
    var blob = Utilities.newBlob(bytes, mime, filename);

    var folder = DriveApp.getFolderById(FOLDER_ID);
    var file = folder.createFile(blob);

    return ContentService
      .createTextOutput(JSON.stringify({ ok: true, id: file.getId(), name: file.getName() }))
      .setMimeType(ContentService.MimeType.JSON);
  } catch (err) {
    return ContentService
      .createTextOutput(JSON.stringify({ ok: false, error: String(err) }))
      .setMimeType(ContentService.MimeType.JSON);
  }
}
