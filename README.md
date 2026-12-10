# Set your heart at ease


## What is this project ?
This a project i made for a competion, the project name is "set you heart at ease" or "طمئن قلبك " in arabic.
this is a hardware project that takes vital info from the user (sender) and shows it in three ways.

## How it works ?
The device  takes vital info from the user (sender) and shows it in three ways:
    -shows it on the sender screen.
    -send these info to a receiver device to show it on its screen.
    -send these info to a server which upload these info to a website to show these info to the user.

<img width="960" height="720" alt="hero preview" src="https://github.com/Uohaana/set-your-heart-at-ease/blob/main/pics/poster/how-it-works.png" />

## How did i make this project ?
### In hardware:
  I used some hardware parts like:
                        -2*esp32 c3 super mini.
                        -2*oled display 0.96 inch.
                        -max30102 sensor.
                        -2*pref board (mini).
                        -2*2 push button  ( 2 pins).
                        -2*passive buzzer.
                        -2*red led.
                        -2*ressitors (100 ohms).

### In software , code , libaries:
  I used :
        - platformio for coding
        - the esp-now library
        - the max 3010x library
        - python flask for the website
        - pythonanywhere.com for the hosting the site

## how to try this project ?
You can try my orject by building it yourself woth these diagrams:

### The sender diagram:
<img width="960" height="720" alt="hero preview" src="https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/sender%20c3%20super%20mini/diagram_sender_c3.png" />

### The reciver diagram:
<img width="960" height="720" alt="hero preview" src="https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/reciver%20c3%20auper%20mini/diagram_receiver_c3.png" />

### codes 
You can also program it throught These codes:

<a href ="https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/sender%20c3%20super%20mini/main_sender_C3_super_mini.cpp"> sender code</a>
and 
<a href ="https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/reciver%20c3%20auper%20mini/main.cpp"> receiver code</a></button>
and
<a href ="https://github.com/Uohaana/set-your-heart-at-ease/blob/main/now%20(code%20and%20design)/the%20web%20app/flask_app.py"> python site flask </a></button> 

### the website
you can see the web site on <a href ="uu1nashat.pythonanywhere.com"> uu1nashat.pythonanywhere.com</a>

### found a bug ?
if you find a bug , you can contact me on <a href ="yohananashaat@gmail.com">yohananashaat@gmail.com</a>

### NOTE
in the website the code is 1111
