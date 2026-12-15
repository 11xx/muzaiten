"""Specialize the static fin placement and the envelope of transmitted rays."""

import math
import sys

from math import asin, cos, sin, sqrt

FINS = 190
NODES = 20
LENS = 1.26
AMBER = 1.52


def source(index):
    # Distance from the sphere center, in local radii. The lens sees a distant
    # collimated strip. The illuminated transport control has a near ring.
    return 4.0 if index == AMBER else math.inf


def orbit(i):
    u = (i + .5) / FINS
    return (math.tau * (u * 5.13 - .14), math.tau * (u * 2.34 + .22),
            u, 19 * u, .52 + .48 * sin(math.pi * u))


def transmit(alpha, index):
    """Exit angle, unpolarized throughput and derivative after two interfaces."""
    beta = asin(sin(alpha) / index)
    ca, cb = cos(alpha), cos(beta)
    rs = (ca - index * cb) / (ca + index * cb)
    rp = (index * ca - cb) / (index * ca + cb)
    power = (1 - (rs*rs + rp*rp)*.5)**2
    psi = asin(sin(alpha)/source(index))
    return 2*(alpha-beta)-psi, power/cos(psi), 2*(1-ca/(index*cb))-ca/(source(index)*cos(psi))


def envelope(alpha, index):
    """The meridional fold is where two neighboring exit rays intersect."""
    delta, _, derivative = transmit(alpha, index)
    a, b = sin(alpha), cos(alpha) / derivative
    return a*sin(delta) + b*cos(delta), a*cos(delta) - b*sin(delta)


def sample(alpha, index, distance):
    delta, _, _ = transmit(alpha, index)
    return (sin(alpha) - distance*sin(delta)) / cos(delta)


def response(index, u):
    # Quadratic spacing resolves the cusp without storing a screen-space image.
    focus = 1/(2 - 2/index - 1/source(index))
    distance = focus + (.99-focus)*u*u
    left, right = 0., math.radians(58)
    for _ in range(56):
        a = .5*(left+right)
        if envelope(a, index)[0] > distance:
            left = a
        else:
            right = a
    a = .5*(left+right)
    _, radius = envelope(a, index)
    delta, power, _ = transmit(a, index)
    # Integrated flux per incident annulus at the fold. Finite source width and
    # the receiver's orientation are evaluated in the fragment shader.
    step = 1.e-4
    curve = (sample(a+step,index,distance) - 2*sample(a,index,distance) +
             sample(a-step,index,distance))/(step*step)
    flux = power * sqrt(2 / max(1.e-7,abs(curve))) * sin(a)*cos(a)
    return max(0.,radius), flux, distance, 2*(focus-.99)*u*math.tan(delta)/(NODES-1)


def emit():
    def row(values):
        print("    {" + ", ".join(float(v).hex()+"f" for v in values) + "},")
    print("static const struct gw_base { float a, b, u, lean, phase; } base[] = {")
    for j in range(FINS):
        row(orbit(j))
    print("};")
    print(f"static const float optics[{NODES*2}][4] = {{")
    for index in (LENS, AMBER):
        for i in range(NODES):
            row(response(index, i/(NODES-1)))
    print("};")


def check():
    for index in (LENS, AMBER):
        table = [response(index, i/(NODES-1)) for i in range(NODES)]
        previous = -1.
        worst = 0.
        for i in range(4097):
            u = i/4096
            radius, flux, distance, tangent = response(index, u)
            assert 0 <= radius < 1 and flux >= 0 and math.isfinite(tangent)
            assert radius + 1e-9 >= previous
            previous = radius
            pos = (NODES-1)*u
            j = min(int(pos),NODES-2)
            t = pos-j
            approx = ((1+2*t)*(1-t)**2*table[j][0] + t**2*(3-2*t)*table[j+1][0] +
                      t*(1-t)**2*table[j][3] - t*t*(1-t)*table[j+1][3])
            worst = max(worst,abs(approx-radius))
        # A direct bundle of rays provides an independent finite-grid envelope.
        for radius, flux, distance, tangent in table:
            actual = max(sample(i*math.radians(60)/8192,index,distance) for i in range(8193))
            assert abs(actual-radius)<1e-6, (actual, radius)
        assert worst < .00006, worst
        print(f"index={index} nodes={NODES} peak interpolation error {worst:.7f} radii")


if __name__ == '__main__':
    if sys.argv[1:] == ['--check']:
        check()
    else:
        emit()
