# Set Your Heart at Ease

## What is this project?
This project was created for a competition. The project name is **"Set Your Heart at Ease"** or **"طمئن قلبك"** in Arabic.

It is a hardware project that collects vital information from a user (sender) and presents it in three ways.

## How does it work?
The device collects vital information from the user (sender) and displays it in three ways:

- Shows the information on the sender's screen.
- Sends the information to a receiver device, which displays it on its screen.
- Sends the information to a server, which uploads it to a website for the user to view.

<img width="960" height="520" alt="How it works" src="https://raw.githubusercontent.com/Uohaana/set-your-heart-at-ease/main/pics/pics/how-it-workss.png" />

## How did I make this project?

### Hardware
I used the following hardware parts:

- 2 × ESP32-C3 Super Mini boards
- 2 × 0.96-inch OLED displays
- 1 × MAX30102 sensor
- 2 × small perf boards
- 4 × 2-pin push buttons
- 2 × passive buzzers
- 2 × red LEDs
- 2 × 100-ohm resistors

### Software, code, and libraries
I used:

- PlatformIO for coding
- The ESP-NOW library
- The MAX3010x library
- Python Flask for the website
- PythonAnywhere for website hosting

## How can I try this project?
You can try it by building it yourself using these diagrams:

### Sender diagram
<img width="960" height="720" alt="Sender diagram" src="https://raw.githubusercontent.com/Uohaana/set-your-heart-at-ease/main/now%20(code%20and%20design)/sender%20c3%20super%20mini/diagram_sender_diagram.png" />

### Receiver diagram
<img width="960" height="720" alt="Receiver diagram" src="https://raw.githubusercontent.com/Uohaana/set-your-heart-at-ease/main/now%20(code%20and%20design)/reciver%20c3%20auper%20mini/receiver_diagram_oled.png" />

### Code
You can also program the device using these code files:

- [Sender code](https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/sender%20c3%20super%20mini/main_sender_C3_super_mini.cpp)
- [Receiver code](https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/reciver%20c3%20auper%20mini/main.cpp)
- [Python Flask website](https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/the%20web%20app/flask_app.py)

### Website
You can view the website at [uu1nashat.pythonanywhere.com](https://uu1nashat.pythonanywhere.com).

### a video ?
You can see a video of the two devices and the site working in here (i used another parts than the diagram because these parts were lost) 

https://github.com/user-attachments/assets/b4c2fae4-28ce-4419-921d-389ee8449152

### ai declaration
i used some ai (claude) to write the parts of the code that i did not know how to make it and for a little debugging

### how to setup
1. you make the sender and reciver devices from the diagrams in diagram sections
2. then you upload the codes to the two devices from [Sender code](https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/sender%20c3%20super%20mini/main_sender_C3_super_mini.cpp)  and [Receiver code](https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/reciver%20c3%20auper%20mini/main.cpp) and change the wifi name and passsword in the code from (wifi name:uu , password:12345678) to your home wifi name and password.
3. do not change the website device code
4. activate the two devices on the same wifi and the wifi network must have connection to the internet to connect with the website  

### where to find these parts
for me (i live in egypt).

1. 2 * esp32 c3 supermini from [amazon](https://www.amazon.eg/-/en/ESP32-C3-Super-Mini-Board-%D9%88%D8%A7%D8%AD%D8%AF%D8%A9/dp/B0G4SG7X1F) costed 2 * 7 usd = 2 * 350 = 700 egp.
2. 1 * max 30102 from [amazon](https://www.amazon.eg/-/en/DIY-Kit-MAX30102-Oximeter-Sensor-Module/dp/B0D811CW8L/ref=asc_df_B0D811CW8L?mcid=6b82e91cfbfa38d1a639058a114251a2&tag=egoshpadde-21&linkCode=df0&hvadid=778076280440&hvpos=&hvnetw=g&hvrand=6857856055125099027&hvpone=&hvptwo=&hvqmt=&hvdev=c&hvdvcmdl=&hvlocint=&hvlocphy=21485&hvtargid=pla-2453718969089&hvcampaign=23100277192&psc=1&hvocijid=6857856055125099027-B0D811CW8L-&hvexpln=0&language=en_AE) costed  5 usd 250 egp.
3. 2 * mini pref boards from [amazon](https://www.amazon.eg/-/en/Prototype-Board-Double-4X6-CM/dp/B0CBG4XFD6/ref=asc_df_B0CBG4XFD6?mcid=2215e5536adb3f979ba8aefee4827f91&tag=egoshpadde-21&linkCode=df0&hvadid=725165253001&hvpos=&hvnetw=g&hvrand=17518859846575428957&hvpone=&hvptwo=&hvqmt=&hvdev=c&hvdvcmdl=&hvlocint=&hvlocphy=21485&hvtargid=pla-2234908978681&hvcampaign=22012004613&psc=1&hvocijid=17518859846575428957-B0CBG4XFD6-&hvexpln=0&language=en_AE) costed 2 * 1.5 usd = 2 * 75 = 150 egp.
4. 4 * 2-pin push buttons  from a local store for 4 * 0.04 usd = 0.16 usd = 8 egp.
5. 2 * passive buzzers from a local store for 2 * 0.20 usd = 0.40 usd = 20 egp.
6. 2 * red LEDs from a local store for 2 * 0.02 usd = 0.04 usd = 2 egp.
7. 2 * 100-ohm resistors from a local store for 2 * 0.20 usd = 0.40 usd = 20 egp.
### Found a bug?
If you find a bug, contact me at [yohananashaat@gmail.com](mailto:yohananashaat@gmail.com) or 
Check out [my portfolio](https://uu-portfolio.vercel.app) for more details.

### Note
The website  device code is `1111` and also in the sender and the receiver code the wifi is uu and the password is 12345678 you nead to change it if you want it to work with your own wifi.
